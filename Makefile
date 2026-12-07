# ESP-IDF project Makefile
# Convenience wrapper around idf.py

# Auto-detect serial port (macOS)
PORT ?= $(firstword $(wildcard /dev/cu.usbserial-* /dev/cu.wchusbserial*))
BAUD ?= 2000000
TZDATA_VERSION ?= 2026f
CLDR_VERSION ?= 49.0.0
CACERT_URL = https://curl.se/ca/cacert.pem
CHRONY_GIT = https://gitlab.com/chrony/chrony.git
# chrony master after 4.9, with leap second support removed; a release tag
# (e.g. 4.10) also works
CHRONY_REF ?= 372462ca6c1a822245544003199a24ebfad1fc0e
# Miroslav Lichvar, chrony release signing key
CHRONY_KEY = 8F375C7E8D0EE125A3D3BD51537E2B76F7680DAC

# Board profile, selected from main/boards/<name>.h. Override with the
# CYD_BOARD env var or `make CYD_BOARD=esp32_2432s024 ...`.
CYD_BOARD ?= esp32_2432s028

# `make PPS_EDGE_LOG=1 ...` logs each 1PPS edge's offset from the
# disciplined clock, for time-interval counter measurements.
PPS_EDGE_LOG ?= 0

IDF = idf.py -D CYD_BOARD=$(CYD_BOARD) -D PPS_EDGE_LOG=$(PPS_EDGE_LOG)
IDF_PORT = $(IDF) -p $(PORT)
IDF_FLASH = $(IDF_PORT) -b $(BAUD)

define check-port
	@if [ -z "$(PORT)" ]; then echo "Error: No serial port found. Set PORT=/dev/..."; exit 1; fi
endef

.PHONY: all build flash app-flash monitor run app-run clean fullclean menuconfig setup update-tzdata update-cldr update-certs update-chrony help

all: build
build:                ; $(IDF) build
flash:                ; $(check-port) && $(IDF_FLASH) flash
app-flash:            ; $(check-port) && $(IDF_FLASH) app-flash
monitor:              ; $(check-port) && $(IDF_PORT) monitor
run:                  ; $(check-port) && $(IDF_FLASH) flash && $(IDF_PORT) monitor
app-run:              ; $(check-port) && $(IDF_FLASH) app-flash && $(IDF_PORT) monitor
clean:                ; $(IDF) clean
fullclean:            ; $(IDF) fullclean && rm -rf build sdkconfig
menuconfig:           ; $(IDF) menuconfig
setup:                ; $(IDF) set-target esp32
update-tzdata:        ; python3 tools/extract_posix.py $(if $(TZDATA_VERSION),--download $(TZDATA_VERSION),--download) --update-ui main/ui_timezone.c
update-cldr:
	python3 tools/update_cldr.py --version $(CLDR_VERSION)
	swift -module-cache-path .cache/swift-module-cache tools/gen_fonts.swift
update-certs:
	@set -e; t=$$(mktemp -d); trap 'rm -rf "$$t"' EXIT; \
	curl -fsSL -o "$$t/cacert.pem" $(CACERT_URL); \
	curl -fsSL -o "$$t/cacert.pem.sha256" $(CACERT_URL).sha256; \
	(cd "$$t" && shasum -a 256 -c cacert.pem.sha256); \
	mv "$$t/cacert.pem" third_party/ca-certificates/cacert.pem; \
	grep -m1 'as of' third_party/ca-certificates/cacert.pem

# The commit is exported from chrony's git repository. Commits are not signed,
# so the nearest release tag behind it must carry a valid signature by
# exactly the release key's fingerprint (checked in a throwaway keyring), and
# version.txt records "<tag>-<commits>-g<hash>" from git describe, as chrony's
# make_release does for a release.  The patches in third_party/chrony/patches are
# applied after the export.
update-chrony:
	@set -e; t=$$(mktemp -d); trap 'rm -rf "$$t"' EXIT; \
	git clone -q $(CHRONY_GIT) "$$t/git"; \
	git -C "$$t/git" -c advice.detachedHead=false checkout -q $(CHRONY_REF); \
	tag=$$(git -C "$$t/git" describe --tags --abbrev=0 HEAD); \
	mkdir -m 700 "$$t/gnupg"; \
	gpg -q --homedir "$$t/gnupg" --keyserver hkps://keys.openpgp.org --recv-keys $(CHRONY_KEY); \
	GNUPGHOME="$$t/gnupg" git -C "$$t/git" verify-tag --raw "$$tag" 2>&1 \
	  | grep -q "^\[GNUPG:\] VALIDSIG $(CHRONY_KEY) "; \
	mkdir "$$t/src"; git -C "$$t/git" archive HEAD | tar -x -C "$$t/src"; \
	git -C "$$t/git" describe --tags HEAD > "$$t/src/version.txt"; \
	rm -rf third_party/chrony/src; mv "$$t/src" third_party/chrony/src; \
	for p in third_party/chrony/patches/*.patch; do \
	  patch -s -p1 -d third_party/chrony/src < "$$p"; echo "applied $$p"; \
	done; \
	echo "signed tag $$tag, $$(git -C "$$t/git" rev-list --count "$$tag"..HEAD) commits after it:"; \
	cat third_party/chrony/src/version.txt

help:
	@echo "Usage: make [target]"
	@echo ""
	@echo "Targets:"
	@echo "  setup      - First-time setup (run after fresh checkout)"
	@echo "  build      - Build the project"
	@echo "  flash      - Build and flash to device"
	@echo "  app-flash  - Flash app only (faster, skips bootloader)"
	@echo "  monitor    - Open serial monitor"
	@echo "  run        - Build, flash, and monitor (most common)"
	@echo "  app-run    - Build, flash app only, and monitor (fastest)"
	@echo "  clean      - Clean build artifacts"
	@echo "  fullclean  - Full clean (removes sdkconfig)"
	@echo "  menuconfig - Open ESP-IDF configuration menu"
	@echo "  update-tzdata - Download tzdata and update timezone table"
	@echo "  update-cldr   - Download CLDR JSON and update generated locale/fonts"
	@echo "  update-certs  - Download Mozilla CA bundle (curl.se) for TLS"
	@echo "  update-chrony - Export and verify chrony (CHRONY_REF) into third_party"
	@echo ""
	@echo "Serial port: $(or $(PORT),<not found>)"
	@echo "Override with: make flash PORT=/dev/cu.usbserial-XXX"
	@echo "Board: $(CYD_BOARD) (override: make CYD_BOARD=esp32_2432s024 ...)"
	@echo "tzdata release: make update-tzdata TZDATA_VERSION=2026f (or latest)"
	@echo "CLDR release:   make update-cldr CLDR_VERSION=49.0.0"
