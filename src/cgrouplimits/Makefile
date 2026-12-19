# droid_lkm_cg.ko - emulated pids controller + time-slice cpu.max quota
#
# The pids controller is ported from ai-luo2006/droidspaces-6.12-pmb110's
# Plan B; the cpu quota (cpu.max + sampling + SIGSTOP/SIGCONT) is original.
# Both live in this one module as components (component.c): one hk engine,
# one load, one vermagic. Either component can be skipped at load time with
# component_blacklist=pids,cpu.
#
# build:
#   make -C <KDIR> M=<here> modules

# hk engine: inline routing for the hot-path probes. cgroup_can_fork fires on
# every fork; a kprobe costs 1-3us per hit, an inline hook is one b
# instruction. The engine's own register_kprobe goes through hk_resolve, so it
# adds no static dependency.
HFILES := hk/hk.o hk/hk_ptr.o hk/hk_patch.o hk/hk_inline.o \
	  hk/hk_kprobe.o hk/hk_kretprobe.o hk/hk_ksym.o hk/hk_cfi.o \
	  hk/hk_redir.o hk/hk_sighook.o hk/hk_flush.o

obj-m := droid_lkm_cg.o
droid_lkm_cg-y := cg_main.o pids_mod.o cpu_mod.o uart_guard.o common.o component.o $(HFILES)
ccflags-y += -DDROID_COMPONENT_BUILD

ccflags-y += -I$(src) -I$(src)/hk
ccflags-y += -Wno-declaration-after-statement -Wno-unused-variable \
	-Wno-unused-function -Wno-strict-prototypes -Wno-gcc-compat \
	-Wno-incompatible-function-pointer-types
