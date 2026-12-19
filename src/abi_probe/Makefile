# SPDX-License-Identifier: GPL-2.0-only
#
# Device-side ABI probe. src/abi is the source of truth for the BTF
# reader; the build stages it as ./abi next to this Makefile.
obj-m += abi_probe.o
abi_probe-y := main.o abi/btf.o abi/fallback.o
ccflags-y += -I$(src)/abi
