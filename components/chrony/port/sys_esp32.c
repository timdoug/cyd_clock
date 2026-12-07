/*
  chronyd/chronyc - Programs for keeping computer clocks accurate.

 **********************************************************************
 * Copyright (C) Richard P. Curnow  1997-2001
 * Copyright (C) J. Hannken-Illjes  2001
 * Copyright (C) Bryan Christianson  2015, 2017, 2020
 * Copyright (C) Domaine Nyquist, A Limited Liability Company  2026
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 **********************************************************************

  =======================================================================

  Driver file for ESP-IDF, derived from the legacy (adjtime-only) path of
  sys_macosx.c.

  ESP-IDF's system clock has no frequency control. Its adjtime() slews a
  pending offset at a fixed rate of 1/64 (15625 ppm) and reports the
  unapplied remainder, matching BSD semantics. The frequency is emulated
  in the sys_macosx.c way: a periodic timeout passes the drift accrued
  since the previous adjustment to adjtime(). The interval here is a
  constant 0.5 s (see DRIFT_REMOVAL_INTERVAL).

  */

#include "config.h"

#include "sysincl.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sys_esp32.h"
#include "local.h"
#include "localp.h"
#include "logging.h"
#include "sched.h"
#include "privops.h"
#include "util.h"

/* ================================================== */

/* This register contains the number of seconds by which the local
   clock was estimated to be fast of reference time at the epoch when
   LCL_ReadRawTime() returned T0 */

static double offset_register;

/* This register contains the epoch to which the offset is referenced */

static struct timespec T0;

/* This register contains the current estimate of the system
   frequency, in absolute (NOT ppm) */

static double current_freq;

/* This register contains the number of seconds of adjustment that
   were passed to adjtime last time it was called. */

static double adjustment_requested;

/* Interval in seconds between adjustments to cancel systematic drift.

   start_adjust() sets the clock ahead of the drift expected over the rest
   of the interval, (interval - elapsed) / 2 * frequency, so the error
   averages zero over an interval.  start_adjust() also runs on every
   cooked time read (get_offset_correction()), which the scheduler makes
   after each wake, at least once a second.  The clock read by the rest
   of the firmware therefore carries that term as a ramp from
   interval / 2 * frequency down to zero.  sys_macosx.c scales the
   interval with the estimated error, up to minutes, to save adjtime()
   calls; at 5 ppm and 64 s the ramp reached 160 us.  A constant 0.5 s
   interval bounds it to 1.25 us at 5 ppm (125 us at chronyd's 500 ppm
   maximum), at the cost of two wakes a second. */

#define DRIFT_REMOVAL_INTERVAL (0.5)

/* ESP-IDF's adjtime() fails with EINVAL above INT_MAX / 1000000 - 1
   seconds (esp_libc time.c) */
#define MAX_ADJTIME (2000.0)

static struct timespec Tdrift;

/* The instant start_adjust()'s adjtime() call started the slew, and the
   slew applied by the time stop_adjust() cancelled it */

static struct timespec Tslew;
static double adjustment_achieved;

/* ================================================== */

/* adjtime() with an accurate remainder.  Since ESP-IDF v6.1,
   esp_libc_timekeeping_adjtime_apply() records the remaining slew before
   advancing the slew to the current time, so the remainder returned
   includes the part applied since the last clock read, and that part
   would be corrected twice.  A read-only call (delta NULL) advances the
   slew under the SDK lock first.  The two calls take the lock separately,
   and the slew advances by 1 us per 64 us of delay between them, so the
   task runs them at the top priority: a preemption by a higher-priority
   task (Wi-Fi, lwIP) would otherwise add 1/64 of its length to the
   remainder.  Interrupts still run, for a few microseconds at most.

   The clock is read into *when right after the call, still at the top
   priority, so *when is the instant the slew started or stopped; a
   preemption after the priority is restored does not move it. */

static int
adjust_time(const struct timeval *delta, struct timeval *olddelta,
            struct timespec *when)
{
  struct timeval remaining;
  UBaseType_t priority = uxTaskPriorityGet(NULL);
  int r;

  vTaskPrioritySet(NULL, configMAX_PRIORITIES - 1);
  r = PRV_AdjustTime(NULL, &remaining);
  if (r >= 0)
    r = PRV_AdjustTime(delta, olddelta);
  LCL_ReadRawTime(when);
  vTaskPrioritySet(NULL, priority);

  return r;
}

/* ================================================== */

static void
clock_initialise(void)
{
  struct timeval newadj, oldadj;

  offset_register = 0.0;
  adjustment_requested = 0.0;
  current_freq = 0.0;

  LCL_ReadRawTime(&T0);
  Tdrift = T0;

  newadj.tv_sec = 0;
  newadj.tv_usec = 0;

  if (adjust_time(&newadj, &oldadj, &Tslew) < 0) {
    LOG_FATAL("adjtime() failed");
  }
}

/* ================================================== */

static void
start_adjust(void)
{
  struct timeval newadj, oldadj;
  struct timespec T1;
  double elapsed, accrued_error, predicted_error, drift_removal_elapsed;
  double adjust_required;
  double rounding_error;
  double old_adjust_remaining;

  /* Determine the amount of error built up since the last adjustment */
  LCL_ReadRawTime(&T1);

  elapsed = UTI_DiffTimespecsToDouble(&T1, &T0);
  accrued_error = elapsed * current_freq;

  drift_removal_elapsed = UTI_DiffTimespecsToDouble(&T1, &Tdrift);

  /* To allow for the clock being stepped either forward or backwards, clamp
     the elapsed time to bounds [ 0.0, DRIFT_REMOVAL_INTERVAL ] */
  drift_removal_elapsed = MIN(MAX(0.0, drift_removal_elapsed), DRIFT_REMOVAL_INTERVAL);

  predicted_error = (DRIFT_REMOVAL_INTERVAL - drift_removal_elapsed) / 2.0 * current_freq;

  DEBUG_LOG("drift_removal_elapsed: %.3f predicted_error: %.3f",
            1.0e6 * drift_removal_elapsed, 1.0e6 * predicted_error);

  adjust_required = - (accrued_error + offset_register + predicted_error);

  /* Pass at most what adjtime() accepts; the rest stays in the offset
     register, like the rounding error, for the next adjustment */
  UTI_DoubleToTimeval(CLAMP(-MAX_ADJTIME, adjust_required, MAX_ADJTIME), &newadj);
  adjustment_requested = UTI_TimevalToDouble(&newadj);
  rounding_error = adjust_required - adjustment_requested;

  if (adjust_time(&newadj, &oldadj, &Tslew) < 0) {
    LOG_FATAL("adjtime() failed");
  }

  old_adjust_remaining = UTI_TimevalToDouble(&oldadj);

  /* Once adjustment_requested is applied, the clock is fast by what was
     not requested: -rounding_error. sys_macosx.c adds +rounding_error,
     which is harmless there (the rounding is below a microsecond) but
     wrong in sign, and here the unrequested part can be the remainder
     beyond MAX_ADJTIME. */
  offset_register = -rounding_error - old_adjust_remaining - predicted_error;

  T0 = T1;
}

/* ================================================== */

static void
stop_adjust(void)
{
  struct timespec T1;
  struct timeval zeroadj, remadj;
  double adjustment_remaining;
  double elapsed, elapsed_plus_adjust;

  zeroadj.tv_sec = 0;
  zeroadj.tv_usec = 0;

  /* T1 is the instant the slew stopped */
  if (adjust_time(&zeroadj, &remadj, &T1) < 0) {
    LOG_FATAL("adjtime() failed");
  }

  elapsed = UTI_DiffTimespecsToDouble(&T1, &T0);
  adjustment_remaining = UTI_TimevalToDouble(&remadj);

  adjustment_achieved = adjustment_requested - adjustment_remaining;
  elapsed_plus_adjust = elapsed - adjustment_achieved;

  offset_register += current_freq * elapsed_plus_adjust - adjustment_remaining;

  adjustment_requested = 0.0;
  T0 = T1;
}

/* ================================================== */

/* Positive offset means system clock is fast of true time, therefore
   slew backwards */

static void
accrue_offset(double offset, double corr_rate)
{
  stop_adjust();
  offset_register += offset;
  start_adjust();
}

/* ================================================== */

/* Positive offset means system clock is fast of true time, therefore
   step backwards */

static int
apply_step_offset(double offset)
{
  struct timespec old_time, new_time, T1;
  UBaseType_t priority;
  int r;

  stop_adjust();

  /* A preemption between the read and the set would leave the clock
     behind by its length; see adjust_time() */
  priority = uxTaskPriorityGet(NULL);
  vTaskPrioritySet(NULL, configMAX_PRIORITIES - 1);
  LCL_ReadRawTime(&old_time);
  UTI_AddDoubleToTimespec(&old_time, -offset, &new_time);
  r = PRV_SetTime(CLOCK_REALTIME, &new_time);
  vTaskPrioritySet(NULL, priority);

  if (r < 0) {
    DEBUG_LOG("clock_settime() failed");
    return 0;
  }

  UTI_AddDoubleToTimespec(&T0, -offset, &T1);
  T0 = T1;

  start_adjust();

  return 1;
}

/* ================================================== */

static double
set_frequency(double new_freq_ppm)
{
  stop_adjust();
  current_freq = new_freq_ppm * 1.0e-6;
  start_adjust();

  return current_freq * 1.0e6;
}

/* ================================================== */

static double
read_frequency(void)
{
  return current_freq * 1.0e6;
}

/* ================================================== */

/* ESP-IDF's adjtime() slews by 1 us per 64 us of esp_timer time
   (esp_libc timekeeping.c).  Measured on the slewed clock itself, the
   rate is 1/65 forward and 1/63 backward: 64 us of esp_timer time read
   as 65 or 63 us. */
#define SLEW_DIVISOR 64.0

/* Slew applied by raw time t by the slew that started at Tslew and had
   applied achieved seconds when stop_adjust() cancelled it */

static double
slew_applied(double achieved, const struct timespec *t)
{
  double elapsed = UTI_DiffTimespecsToDouble(t, &Tslew), max;

  if (elapsed <= 0.0)
    return 0.0;
  if (achieved > 0.0) {
    max = elapsed / (SLEW_DIVISOR + 1.0);
    return MIN(achieved, max);
  }
  max = elapsed / (SLEW_DIVISOR - 1.0);
  return MAX(achieved, -max);
}

/* ================================================== */

/* stop_adjust() gives the correction for the instant the slew stopped
   (T0), but the correction is wanted for raw, which can be earlier (a
   timestamp taken before a preemption).  The clock gains the drift and
   the slew applied between the two, so those are taken back out:
   corr(raw) = corr(T0) + freq * (T0 - raw) + S(T0) - S(raw), with S the
   slew applied since Tslew.  S(T0) is the slew stop_adjust() measured.
   For a raw from before Tslew, the slew history is not kept, and the
   most a slew could have moved the clock over the gap is reported as
   error. */

static void
get_offset_correction(struct timespec *raw,
                      double *corr, double *err)
{
  double since_raw, unknown = 0.0;

  stop_adjust();

  *corr = -offset_register;
  since_raw = UTI_DiffTimespecsToDouble(&T0, raw);
  if (since_raw > 0.0) {
    *corr += current_freq * since_raw + adjustment_achieved -
             slew_applied(adjustment_achieved, raw);
    unknown = MAX(0.0, UTI_DiffTimespecsToDouble(&Tslew, raw)) /
              (SLEW_DIVISOR - 1.0);
  }

  start_adjust();

  if (err)
    *err = unknown;
}

/* ================================================== */

/* Cancel systematic drift */

static SCH_TimeoutID drift_removal_id;

/* ================================================== */
/* This is the timer callback routine which is called periodically to
   invoke a time adjustment to take out the drift. Without it, the clock
   read by the rest of the firmware would be off by the drift accrued since
   get_offset_correction() was last called. */

static void
drift_removal_timeout(SCH_ArbitraryArgument not_used)
{

  stop_adjust();

  LCL_ReadRawTime(&Tdrift);

  start_adjust();

  drift_removal_id = SCH_AddTimeoutByDelay(DRIFT_REMOVAL_INTERVAL, drift_removal_timeout, NULL);
}

/* ================================================== */

void
SYS_ESP32_Initialise(void)
{
  clock_initialise();

  lcl_RegisterSystemDrivers(read_frequency, set_frequency,
                            accrue_offset, apply_step_offset,
                            get_offset_correction,
                            NULL);

  drift_removal_id = SCH_AddTimeoutByDelay(DRIFT_REMOVAL_INTERVAL, drift_removal_timeout, NULL);
}

/* ================================================== */

void
SYS_ESP32_Finalise(void)
{
  SCH_RemoveTimeout(drift_removal_id);
}
