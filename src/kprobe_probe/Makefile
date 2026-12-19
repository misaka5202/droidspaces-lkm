# kprobe coverage probe: CI-only module, never packaged.
#
# The hk layer is compiled in whole here, exactly like devtmpfs_lkm does it.
# No KallRecon is linked: the probe installs no resolver, every symbol comes
# from hk's own lookup path.
#
# Built by .github/workflows/qemu.yml in an assembled directory that contains
# hk/ and this main.c, so all paths stay relative to $(src).

obj-m := kprobe_probe.o

HFILES := hk/hk.o hk/hk_ptr.o hk/hk_patch.o hk/hk_inline.o \
	  hk/hk_kprobe.o hk/hk_kretprobe.o hk/hk_ksym.o hk/hk_cfi.o \
	  hk/hk_redir.o hk/hk_sighook.o hk/hk_flush.o

kprobe_probe-y := main.o $(HFILES)

ccflags-y += -I$(src) -I$(src)/hk
ccflags-y += -Wno-declaration-after-statement -Wno-unused-variable \
	-Wno-unused-function -Wno-strict-prototypes -Wno-missing-prototypes \
	-Wno-incompatible-function-pointer-types -Wno-gcc-compat
