# droidspaces_core.ko - container support components in one module
#
# Sources are staged into one build directory by scripts/build_modules.sh:
#   src/core/           core_main.o component.o
#   src/cgrouplimits/   pids_mod.o cpu_mod.o uart_guard.o common.o
#   src/devtmpfs_lkm/   devtmpfs_main.o devtmpfs.o (+ compat_61.h forced include)
#   src/net_ip6nat/     ip6table_nat_core.o ip6t_nat_shim.o (+ ip6t_nat_shim.h)
#   kernel drivers/net/ macvlan.c (copied and rewritten by patch_macvlan.py)
#   src/hk/             hk engine objects
#
# Every component can be skipped at load time with component_blacklist=pids,cpu
# or component_blacklist=devtmpfs,ip6nat. One hk engine, one load, one vermagic.

HFILES := hk/hk.o hk/hk_ptr.o hk/hk_patch.o hk/hk_inline.o \
	  hk/hk_kprobe.o hk/hk_kretprobe.o hk/hk_ksym.o hk/hk_cfi.o \
	  hk/hk_redir.o hk/hk_sighook.o hk/hk_flush.o

obj-m := droidspaces_core.o
droidspaces_core-y := core_main.o component.o \
		      pids_mod.o cpu_mod.o uart_guard.o common.o \
		      devtmpfs_main.o devtmpfs.o ip6table_nat_core.o ip6t_nat_shim.o \
		      macvlan.o $(HFILES)

# -include compat_61.h: inserted before all includes of devtmpfs.c
CFLAGS_devtmpfs.o := -include $(src)/compat_61.h
# redirect the 9 unexported ip6t netfilter symbols to the runtime shim
CFLAGS_ip6table_nat_core.o := -include $(src)/ip6t_nat_shim.h
# the standalone macvlan build passed -DCONFIG_MACVLAN=1 via ccflags-y
CFLAGS_macvlan.o := -DCONFIG_MACVLAN=1

ccflags-y += -DDROID_COMPONENT_BUILD
ccflags-y += -I$(src) -I$(src)/hk
ccflags-y += -Wno-declaration-after-statement -Wno-unused-variable \
	-Wno-unused-function -Wno-strict-prototypes -Wno-missing-prototypes \
	-Wno-incompatible-function-pointer-types -Wno-gcc-compat
