# droidspaces_core.ko - container support components in one module
#
# Sources are staged into one build directory by scripts/build_modules.sh:
#   src/core/           core_main.o component.o
#   src/cgroup_limits/   pids_mod.o cpu_mod.o uart_guard.o common.o
#   src/devtmpfs/   devtmpfs_main.o devtmpfs.o (+ compat_61.h forced include)
#   src/ip6nat/     ip6table_nat_core.o ip6t_nat_shim.o (+ ip6t_nat_shim.h)
#   kernel drivers/net/ macvlan.c (copied and rewritten by patch_macvlan.py)
#   src/lkm4ctr/        vendor/ and glue/ under lkm4ctr/ (hk objects excluded)
#   src/hk/             hk engine objects (the only hook engine in this module)
#
# Every component can be skipped at load time with component_blacklist=pids,cpu
# or component_blacklist=devtmpfs,ip6nat. One hk engine, one load, one vermagic.

HFILES := hk/hk.o hk/hk_ptr.o hk/hk_patch.o hk/hk_inline.o \
	  hk/hk_kprobe.o hk/hk_kretprobe.o hk/hk_ksym.o hk/hk_cfi.o \
	  hk/hk_redir.o hk/hk_sighook.o hk/hk_flush.o

# ---------------------------------------------------------------------------
# lkm4ctr objects (staged as lkm4ctr/vendor + lkm4ctr/glue)
#
# lkm4ctr carries its own copy of the hk engine upstream. The merged module
# keeps exactly one engine - src/hk here - so the lkm4ctr hk objects are left
# out and lkm4ctr/glue/hk is the src/hk header tree at build time.
# ---------------------------------------------------------------------------
LKM4CTR := lkm4ctr

LKM4CTR_GLUE_OBJS := \
	$(LKM4CTR)/glue/droid_trim_symbols.o \
	$(LKM4CTR)/glue/lkm4ctr_main.o \
	$(LKM4CTR)/glue/lkm4ctr_log.o \
	$(LKM4CTR)/glue/lkm4ctr_diagfs.o \
	$(LKM4CTR)/glue/lkm4ctr_hotreload.o \
	$(LKM4CTR)/glue/helper.sh.o \
	$(LKM4CTR)/glue/readme.txt.o \
	$(LKM4CTR)/glue/shadow_hijack.o \
	$(LKM4CTR)/glue/droid_syscall_table.o \
	$(LKM4CTR)/glue/droid_shadow_inline.o \
	$(LKM4CTR)/glue/droid_vendor_hooks.o \
	$(LKM4CTR)/glue/vendor_kernel_ipc_syscalls.o \
	$(LKM4CTR)/glue/droid_ipc_mount.o \
	$(LKM4CTR)/glue/vendor_kernel_ipc_compat.o \
	$(LKM4CTR)/glue/droid_ipc_callbacks.o \
	$(LKM4CTR)/glue/vendor_kernel_module.o \
	$(LKM4CTR)/glue/droid_nsfs_lifecycle.o \
	$(LKM4CTR)/glue/vendor_kernel_syscalls.o \
	$(LKM4CTR)/glue/vendor_kernel_syscalls_userns.o \
	$(LKM4CTR)/glue/vendor_kernel_procfs.o \
	$(LKM4CTR)/glue/droid_procfs_userns.o \
	$(LKM4CTR)/glue/droid_proc_pidns.o \
	$(LKM4CTR)/glue/droid_idmap_unlock.o \
	$(LKM4CTR)/glue/droid_idmap_vfs.o \
	$(LKM4CTR)/glue/droid_overlay.o \
	$(LKM4CTR)/glue/vendor_kernel_ovl_vfs_compat.o \
	$(LKM4CTR)/glue/vendor_kernel_diag.o \
	$(LKM4CTR)/glue/vendor_kernel_compat.o

LKM4CTR_VENDOR_OBJS := \
	$(LKM4CTR)/vendor/kernel/utsname.o \
	$(LKM4CTR)/vendor/kernel/nsproxy.o \
	$(LKM4CTR)/vendor/kernel/pid_namespace.o \
	$(LKM4CTR)/vendor/kernel/user_namespace.o \
	$(LKM4CTR)/vendor/kernel/cgroup/namespace.o \
	$(LKM4CTR)/vendor/kernel/time/namespace.o \
	$(LKM4CTR)/vendor/ipc/namespace.o \
	$(LKM4CTR)/vendor/ipc/util.o \
	$(LKM4CTR)/vendor/ipc/msgutil.o \
	$(LKM4CTR)/vendor/ipc/msg.o \
	$(LKM4CTR)/vendor/ipc/sem.o \
	$(LKM4CTR)/vendor/ipc/shm.o \
	$(LKM4CTR)/vendor/ipc/mqueue.o \
	$(LKM4CTR)/vendor/ipc/compat.o \
	$(LKM4CTR)/vendor/fs/nsfs.o

LKM4CTR_OVL_OBJS := \
	$(LKM4CTR)/vendor/fs/overlayfs/super.o \
	$(LKM4CTR)/vendor/fs/overlayfs/namei.o \
	$(LKM4CTR)/vendor/fs/overlayfs/util.o \
	$(LKM4CTR)/vendor/fs/overlayfs/inode.o \
	$(LKM4CTR)/vendor/fs/overlayfs/dir.o \
	$(LKM4CTR)/vendor/fs/overlayfs/readdir.o \
	$(LKM4CTR)/vendor/fs/overlayfs/copy_up.o \
	$(LKM4CTR)/vendor/fs/overlayfs/export.o \
	$(LKM4CTR)/vendor/fs/overlayfs/file.o \
	$(LKM4CTR)/vendor/fs/overlayfs/params.o \
	$(LKM4CTR)/vendor/fs/overlayfs/xattrs.o

obj-m := droidspaces_core.o
droidspaces_core-y := core_main.o component.o \
		      $(LKM4CTR_GLUE_OBJS) $(LKM4CTR_VENDOR_OBJS) $(LKM4CTR_OVL_OBJS) \
		      pids_mod.o cpu_mod.o uart_guard.o common.o \
		      devtmpfs_main.o devtmpfs.o ip6table_nat_core.o ip6t_nat_shim.o \
		      macvlan.o $(HFILES)

# -include compat_61.h: inserted before all includes of devtmpfs.c
CFLAGS_devtmpfs.o := -include $(src)/compat_61.h
# redirect the 9 unexported ip6t netfilter symbols to the runtime shim
CFLAGS_ip6table_nat_core.o := -include $(src)/ip6t_nat_shim.h
# the standalone macvlan build passed -DCONFIG_MACVLAN=1 via ccflags-y
CFLAGS_macvlan.o := -DCONFIG_MACVLAN=1

# lkm4ctr vendors a rewritten pid_namespace.c that is not kbuild-standard.
OBJECT_FILES_NON_STANDARD_$(LKM4CTR)/vendor/kernel/pid_namespace.o := y

# Objects that call runtime-resolved pointers must not carry CFI checks
# (list carried over from lkm4ctr/vendor/Makefile, paths prefixed).
LKM4CTR_CFI_UNSAFE_OBJS := \
	$(LKM4CTR)/glue/lkm4ctr_hotreload.o \
	$(LKM4CTR)/vendor/ipc/msgutil.o \
	$(LKM4CTR)/vendor/ipc/compat.o \
	$(LKM4CTR)/glue/vendor_kernel_ipc_syscalls.o \
	$(LKM4CTR)/glue/vendor_kernel_ipc_compat.o \
	$(LKM4CTR)/glue/vendor_kernel_module.o \
	$(LKM4CTR)/glue/vendor_kernel_syscalls.o \
	$(LKM4CTR)/glue/vendor_kernel_syscalls_userns.o \
	$(LKM4CTR)/glue/droid_overlay.o \
	$(LKM4CTR)/glue/vendor_kernel_ovl_vfs_compat.o \
	$(LKM4CTR)/glue/vendor_kernel_diag.o \
	$(LKM4CTR)/glue/droid_nsfs_lifecycle.o \
	$(LKM4CTR)/glue/vendor_kernel_procfs.o
$(foreach o,$(LKM4CTR_CFI_UNSAFE_OBJS),$(eval CFLAGS_REMOVE_$(o) += $(CC_FLAGS_CFI)))

ccflags-y += -DDROID_COMPONENT_BUILD
ccflags-y += -DCONFIG_LKM4CTR_LOG_DMESG=1
ccflags-y += -I$(src) -I$(src)/hk
ccflags-y += -I$(src)/$(LKM4CTR)/glue
# Android 17-6.18 procfs stores the exact target PID in its private inode;
# compile the accessor against this KMI's own fs/proc/internal.h.
ccflags-y += -I$(srctree)/fs
ccflags-y += -Wno-declaration-after-statement -Wno-unused-variable \
	-Wno-unused-function -Wno-strict-prototypes -Wno-missing-prototypes \
	-Wno-incompatible-function-pointer-types -Wno-gcc-compat
