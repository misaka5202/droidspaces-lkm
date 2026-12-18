# kprobe coverage probe: CI-only module, never packaged.
#
# The hk layer is compiled in whole here, exactly like devtmpfs_lkm does it:
# hk_kprobe depends on hk(符号解析) -> hk_ksym -> kallrecon, and linking the
# whole layer is simpler than chasing the last missing symbol.
#
# Built by .github/workflows/qemu.yml in an assembled directory that contains
# hk/, kallrecon/ and this main.c, so all paths stay relative to $(src).

obj-m := kprobe_probe.o

HFILES := hk/hk.o hk/hk_ptr.o hk/hk_patch.o hk/hk_inline.o \
	  hk/hk_kprobe.o hk/hk_kretprobe.o hk/hk_ksym.o hk/hk_cfi.o \
	  hk/hk_redir.o hk/hk_sighook.o hk/hk_flush.o

kprobe_probe-y := main.o $(HFILES) \
	kallrecon/core.o kallrecon/access.o kallrecon/discover.o kallrecon/symbol.o kallrecon/slide.o \
	kallrecon/fastboot.o kallrecon/hint.o kallrecon/variant.o kallrecon/anchor.o

ccflags-y += -I$(src) -I$(src)/hk -I$(src)/kallrecon
ccflags-y += -Wno-declaration-after-statement -Wno-unused-variable \
	-Wno-unused-function -Wno-strict-prototypes -Wno-missing-prototypes \
	-Wno-incompatible-function-pointer-types -Wno-gcc-compat
