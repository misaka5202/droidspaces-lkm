obj-m := ip6table_nat.o

# hk 引擎负责运行时解析（三条路径）；KallRecon 仍保留给数据锚点。
# The hk engine does the runtime resolution (three paths); KallRecon stays for
# the data anchors.
HFILES := hk/hk.o hk/hk_ptr.o hk/hk_patch.o hk/hk_inline.o 	  hk/hk_kprobe.o hk/hk_kretprobe.o hk/hk_ksym.o hk/hk_cfi.o 	  hk/hk_redir.o hk/hk_sighook.o hk/hk_flush.o

ip6table_nat-y := ip6table_nat_core.o ip6t_nat_shim.o $(HFILES) \
	kallrecon/core.o kallrecon/access.o kallrecon/discover.o kallrecon/symbol.o kallrecon/slide.o \
	kallrecon/fastboot.o kallrecon/hint.o kallrecon/variant.o kallrecon/anchor.o

# 9 个未导出符号重定向
CFLAGS_ip6table_nat_core.o := -include $(src)/ip6t_nat_shim.h

# KallRecon: 恢复内核 kallsyms 表，模块自解析地址
ccflags-y += -Wno-declaration-after-statement -Wno-unused-variable \
	-Wno-unused-function -Wno-strict-prototypes -Wno-gcc-compat
ccflags-y += -I$(src)/kallrecon -I$(src)/hk
