# chrony

chronyd, the NTP implementation of the chrony project, vendored in `src/`
and built for ESP-IDF by `components/chrony`. `src/` is the upstream export
plus the patches in `patches/`:

- `dns-notify-poll.patch`: the resolver thread also sets a flag when a
  lookup ends, checked once a second. The completion pipe is a loopback UDP
  pair here, which loses the byte when lwIP is out of buffers, and a lost
  notification blocked every later lookup.
- `nts-min-cookies.patch`: every NTS request asks for at least four cookies.
  The NTS servers of PTB and BEV drop requests too small for a response with
  four cookies, so with stock chronyd they answer one request in four.

The platform code that chrony's `./configure` would select on a Unix host
lives in `components/chrony/port/` instead of being patched into `src/`:

- `sys_esp32.c`: system clock driver (adjtime-based, after `sys_macosx.c`)
- `tls_mbedtls.c`, `siv_mbedtls.c`: NTS-KE TLS and AES-SIV-CMAC on mbedTLS
- `chronyd_esp.c`: entry point in place of `main.c`; the app interface is
  `components/chrony/include/chronyd_esp.h`
- `nts_server_stubs.c`: the device is an NTS client only
- `include/`: `config.h` and POSIX headers newlib/lwIP lack

`upstream/` holds a fix found in chrony's own code during the port, written
up for the chrony-dev list and not yet sent.

Source: https://gitlab.com/chrony/chrony.git, commit
372462ca6c1a822245544003199a24ebfad1fc0e on master (`src/version.txt`:
4.9-17-g372462c): the 4.9 release plus the removal of leap second support
and later fixes.
Commits are not signed; the 4.9 tag that the commit builds on is, by Miroslav
Lichvar (8F375C7E8D0EE125A3D3BD51537E2B76F7680DAC).
License: GNU General Public License version 2 only (`src/COPYING`)

Update with:

```sh
make update-chrony CHRONY_REF=<commit or tag>
```

The commit is exported with `git archive` into `src/` after the signature
on the nearest release tag behind it is checked, `version.txt` is written
from `git describe` (it sets the version chronyd reports), and the patches
in `patches/` are applied; a patch that no longer applies stops the update. A git
export lacks the generated files of a release tarball (man pages,
`getdate.c`), none of which the firmware builds. Review
`components/chrony/CMakeLists.txt` (object list) and `port/include/config.h`
against the new source's `configure` and `Makefile.in`, then update the
commit above and `CHRONY_REF` in the Makefile.
