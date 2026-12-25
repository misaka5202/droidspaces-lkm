// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 dere3046
 *
 * devtmpfs, ported from drivers/base/devtmpfs.c (android16-6.12) because this
 * device kernel is built with CONFIG_DEVTMPFS off.
 *
 * The shape is upstream's. An internal mount holds the node tree, a kernel
 * thread owns it, and the driver core feeds it one request per device. A mount
 * of "devtmpfs" by anyone returns that same superblock, which is what makes it
 * one /dev for the whole system.
 *
 * Four things differ from upstream, all deliberate.
 *
 *   - Upstream mounts the result over /dev during boot. This module is loaded
 *     long after the platform's device manager has built /dev, and mounting over
 *     it would hide the nodes already there, labels included. The filesystem is
 *     registered and fully usable, and nothing is mounted by itself.
 *   - Upstream resolves the names the driver core reports as relative paths
 *     inside a chroot its worker thread makes for itself. That needs
 *     ksys_unshare(), init_mount() and init_chroot(), and the first version of
 *     this port found out why it cannot be copied: path_init() returns early for
 *     the string "/" without following the mount just put there, so the chroot
 *     silently did not happen and every node landed in the host root. The names
 *     are walked as dentries inside the internal mount here, which cannot
 *     resolve anywhere else.
 *   - Upstream is built in and never tears down. This keeps a reference to the
 *     module in the superblock (.owner below), which is the kernel's own way of
 *     saying "my superblock points at my memory": rmmod is refused while any
 *     mount of devtmpfs is still alive, including one that was lazily unmounted
 *     and is waiting for its deferred cleanup. The internal mount is what keeps
 *     a superblock alive in the quiet case, so it is dropped by an explicit
 *     release step (/sys/module/droid_lkm_misc/parameters/release) before
 *     unloading, the same discipline as unmounting a filesystem before rmmod.
 *   - Upstream sees every device register from early boot. This walks the
 *     devices that already exist first, through devices_kset.
 *
 * devtmpfs_create_node() and devtmpfs_delete_node() are what device_add() and
 * device_del() call, and those two calls are compiled out with the same option,
 * so this hooks those two functions instead. device_get_devnode() lives in
 * drivers/base/core.c and is present either way, so it is called, not ported.
 */

#include <linux/sched.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/path.h>
#include <linux/dcache.h>
#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/ramfs.h>
#include <linux/shmem_fs.h>
#include <linux/mount.h>
#include <uapi/linux/mount.h>
#include <linux/stat.h>
/*
 * linux/mnt_idmapping.h only appeared in 6.3; 5.10 / 5.15 do not have it.
 * compat_61.h already maps &nop_mnt_idmap to &init_user_ns on old kernels, so
 * simply skip the include; nothing declared in that header is needed.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
#include <linux/mnt_idmapping.h>
#endif

#include "misc.h"
#include "misc_ksym.h"
#include "misc_proc.h"
#include "hk_inline.h"
#include "hk.h"
#include "hk_cfi.h"
#include <linux/uaccess.h>
#include "devtmpfs.h"

struct droid_lkm_devtmpfs_ksym {
	struct vfsmount *(*vfs_kern_mount)(struct file_system_type *type, int flags,
					   const char *name, void *data);
	int (*register_filesystem)(struct file_system_type *fs);
	int (*unregister_filesystem)(struct file_system_type *fs);
	int (*reconfigure_single)(struct super_block *s, int flags, void *data);
	void (*deactivate_locked_super)(struct super_block *s);
	void (*kern_unmount)(struct vfsmount *mnt);
	int (*shmem_init_fs_context)(struct fs_context *fc);
	void (*kill_litter_super)(struct super_block *sb);

	struct dentry *(*lookup_one_len)(const char *name, struct dentry *base, int len);
	/* namespaced export (VFS_internal_...), so resolved rather than imported */
	struct dentry *(*dget_parent)(struct dentry *dentry);
	int (*vfs_mknod)(void *idmap, struct inode *dir,
			 struct dentry *dentry, umode_t mode, dev_t dev);
	int (*vfs_mkdir)(void *idmap, struct inode *dir,
			 struct dentry *dentry, umode_t mode);
	int (*notify_change)(void *idmap, struct dentry *dentry,
			     struct iattr *attr, struct inode **delegated_inode);
	int (*vfs_unlink)(void *idmap, struct inode *dir,
			  struct dentry *dentry, struct inode **delegated_inode);
	int (*vfs_rmdir)(void *idmap, struct inode *dir,
			 struct dentry *dentry);
	int (*vfs_getattr)(const struct path *path, struct kstat *stat,
			   u32 request_mask, unsigned int query_flags);

	const char *(*device_get_devnode)(const struct device *dev, umode_t *mode,
					  kuid_t *uid, kgid_t *gid, const char **tmp);
	const struct class *block_class;
	/* every device the driver core knows, walked once to fill the tree */
	struct kset *devices_kset;
};

static struct droid_lkm_devtmpfs_ksym droid_lkm_devtmpfs_ks;

/*
 * CFI checks the target of an indirect call against the type hash of the
 * call site. vfs_kern_mount is resolved at runtime from kallsyms, so the
 * compiler never sees it and cannot match the hash - on 5.15 this panics
 * with "CFI failure (target: vfs_kern_mount+0x0/0x1f0)". A __nocfi wrapper
 * skips the check for exactly this call.
 */
static __nocfi noinline struct vfsmount *droid_lkm_devtmpfs_mount(struct file_system_type *type,
								  int flags, const char *name,
								  void *data)
{
	return droid_lkm_devtmpfs_ks.vfs_kern_mount(type, flags, name, data);
}

static __nocfi noinline int droid_lkm_devtmpfs_register(struct file_system_type *type)
{
	return droid_lkm_devtmpfs_ks.register_filesystem(type);
}

static __nocfi noinline int droid_lkm_devtmpfs_unregister(struct file_system_type *type)
{
	return droid_lkm_devtmpfs_ks.unregister_filesystem(type);
}

/*
 * Outgoing calls to runtime-resolved kernel pointers live in __nocfi noinline
 * helpers while the file_system_type callbacks below keep normal kCFI
 * instrumentation. This lets devtmpfs mount cleanly under strict
 * CONFIG_CFI_CLANG=y WITHOUT ever calling hk_cfi_bypass() or weakening
 * kernel-wide CFI!
 */
static __nocfi noinline int devtmpfs_call_shmem_init_fc(struct fs_context *fc)
{
	return droid_lkm_devtmpfs_ks.shmem_init_fs_context(fc);
}

static __nocfi noinline void devtmpfs_call_kill_litter_super(struct super_block *sb)
{
	droid_lkm_devtmpfs_ks.kill_litter_super(sb);
}

static __nocfi noinline int devtmpfs_call_reconfigure_single(struct super_block *s,
							     int flags, void *data)
{
	return droid_lkm_devtmpfs_ks.reconfigure_single(s, flags, data);
}

static __nocfi noinline void devtmpfs_call_deactivate_locked_super(struct super_block *s)
{
	droid_lkm_devtmpfs_ks.deactivate_locked_super(s);
}

static __nocfi noinline void devtmpfs_call_kern_unmount(struct vfsmount *mnt)
{
	droid_lkm_devtmpfs_ks.kern_unmount(mnt);
}

static __nocfi noinline struct dentry *devtmpfs_call_lookup_one_len(const char *name,
								    struct dentry *base,
								    int len)
{
	return droid_lkm_devtmpfs_ks.lookup_one_len(name, base, len);
}

static __nocfi noinline struct dentry *devtmpfs_call_dget_parent(struct dentry *dentry)
{
	return droid_lkm_devtmpfs_ks.dget_parent(dentry);
}

static __nocfi noinline int devtmpfs_call_vfs_mknod(void *idmap, struct inode *dir,
						    struct dentry *dentry, umode_t mode,
						    dev_t dev)
{
	return droid_lkm_devtmpfs_ks.vfs_mknod(idmap, dir, dentry, mode, dev);
}

static __nocfi noinline int devtmpfs_call_vfs_mkdir(void *idmap, struct inode *dir,
						    struct dentry *dentry, umode_t mode)
{
	return droid_lkm_devtmpfs_ks.vfs_mkdir(idmap, dir, dentry, mode);
}

static __nocfi noinline int devtmpfs_call_notify_change(void *idmap, struct dentry *dentry,
							struct iattr *attr,
							struct inode **delegated_inode)
{
	return droid_lkm_devtmpfs_ks.notify_change(idmap, dentry, attr, delegated_inode);
}

static __nocfi noinline int devtmpfs_call_vfs_unlink(void *idmap, struct inode *dir,
						     struct dentry *dentry,
						     struct inode **delegated_inode)
{
	return droid_lkm_devtmpfs_ks.vfs_unlink(idmap, dir, dentry, delegated_inode);
}

static __nocfi noinline int devtmpfs_call_vfs_rmdir(void *idmap, struct inode *dir,
						    struct dentry *dentry)
{
	return droid_lkm_devtmpfs_ks.vfs_rmdir(idmap, dir, dentry);
}

static __nocfi noinline int devtmpfs_call_vfs_getattr(const struct path *path,
						      struct kstat *stat,
						      u32 request_mask,
						      unsigned int query_flags)
{
	return droid_lkm_devtmpfs_ks.vfs_getattr(path, stat, request_mask, query_flags);
}

static __nocfi noinline const char *devtmpfs_call_device_get_devnode(
		const struct device *dev, umode_t *mode,
		kuid_t *uid, kgid_t *gid, const char **tmp)
{
	return droid_lkm_devtmpfs_ks.device_get_devnode(dev, mode, uid, gid, tmp);
}

/* Strict-kCFI callbacks installed into droid_lkm_devtmpfs_internal_type. */
static int droid_lkm_devtmpfs_init_fs_context(struct fs_context *fc)
{
	return devtmpfs_call_shmem_init_fc(fc);
}

static void droid_lkm_devtmpfs_kill_sb(struct super_block *sb)
{
	devtmpfs_call_kill_litter_super(sb);
}

static struct task_struct *droid_lkm_devtmpfs_thread;
static struct vfsmount *droid_lkm_devtmpfs_mnt;
static struct file_system_type *droid_lkm_devtmpfs_active_type;
static bool droid_lkm_devtmpfs_registered;
static unsigned long droid_lkm_devtmpfs_nodes;

static struct hk_inline droid_lkm_devtmpfs_add_hook;
static struct hk_inline droid_lkm_devtmpfs_del_hook;
static int (*droid_lkm_devtmpfs_add_orig)(struct device *dev);
static void (*droid_lkm_devtmpfs_del_orig)(struct device *dev);

/* upstream's is_blockdev(), which is a static inline in drivers/base/base.h */
static bool droid_lkm_devtmpfs_is_blockdev(struct device *dev)
{
	return droid_lkm_devtmpfs_ks.block_class &&
	       dev->class == droid_lkm_devtmpfs_ks.block_class;
}

static DEFINE_SPINLOCK(droid_lkm_devtmpfs_req_lock);

struct droid_lkm_devtmpfs_req {
	struct droid_lkm_devtmpfs_req *next;
	struct completion done;
	int err;
	const char *name;
	umode_t mode;	/* 0 means delete */
	kuid_t uid;
	kgid_t gid;
	struct device *dev;
};

static struct droid_lkm_devtmpfs_req *droid_lkm_devtmpfs_requests;

/* mount setup against teardown, so a release cannot kill the superblock mid mount */
static DEFINE_MUTEX(droid_lkm_devtmpfs_lock);

static struct dentry *droid_lkm_devtmpfs_public_mount(struct file_system_type *fs_type,
						      int flags, const char *dev_name,
						      void *data)
{
	struct super_block *s;
	struct dentry *root;
	int err;

	mutex_lock(&droid_lkm_devtmpfs_lock);

	if (!droid_lkm_devtmpfs_mnt) {
		mutex_unlock(&droid_lkm_devtmpfs_lock);
		return ERR_PTR(-ENODEV);
	}

	/* one instance for the whole system, the internal superblock */
	s = droid_lkm_devtmpfs_mnt->mnt_sb;
	atomic_inc(&s->s_active);
	down_write(&s->s_umount);
	err = devtmpfs_call_reconfigure_single(s, flags, data);
	if (err < 0) {
		devtmpfs_call_deactivate_locked_super(s);
		mutex_unlock(&droid_lkm_devtmpfs_lock);
		return ERR_PTR(err);
	}

	root = dget(s->s_root);
	mutex_unlock(&droid_lkm_devtmpfs_lock);

	return root;
}

static struct file_system_type droid_lkm_devtmpfs_internal_type = {
	.name		= "devtmpfs",
	.init_fs_context = droid_lkm_devtmpfs_init_fs_context,
	.kill_sb	= droid_lkm_devtmpfs_kill_sb,
	/* alloc_super() refs the type owner and deactivate puts it back, so a live sb pins the module */
	.owner		= THIS_MODULE,
};

static struct file_system_type droid_lkm_devtmpfs_type = {
	.name		= "devtmpfs",
	.mount		= droid_lkm_devtmpfs_public_mount,
	/*
	 * Without this line get_fs_type() does not call try_module_get(). After a container has mounted devtmpfs,
	 * super_block->s_type still points into this module's memory while rmmod still succeeds. Once unloaded,
	 * the next open reads the inode in vfs_open, hits the dangling pointer and panics the system.
	 * With owner set, the module cannot be unloaded while any sb is alive (rmmod reports EBUSY). This is the only
	 * hard guarantee that every sb is dead before unload.
	 */
	.owner		= THIS_MODULE,
};

/*
 * Used in probe=2 (register-only mode, default for droidspaces_core): no
 * permanent internal mount is kept alive while idle (so rmmod works cleanly
 * with zero module_put warnings when no container is mounted), while every
 * active container `mount -t devtmpfs` gets its own isolated shmem-backed
 * superblock whose s_type->owner pins THIS_MODULE until unmounted.
 */
static struct file_system_type droid_lkm_devtmpfs_probe2_type = {
	.name		 = "devtmpfs",
	.init_fs_context = droid_lkm_devtmpfs_init_fs_context,
	.kill_sb	 = droid_lkm_devtmpfs_kill_sb,
	.fs_flags	 = FS_USERNS_MOUNT,
	.owner		 = THIS_MODULE,
};

static int droid_lkm_devtmpfs_submit(struct droid_lkm_devtmpfs_req *req,
				     const char *tmp)
{
	init_completion(&req->done);

	spin_lock(&droid_lkm_devtmpfs_req_lock);
	if (!droid_lkm_devtmpfs_thread) {
		spin_unlock(&droid_lkm_devtmpfs_req_lock);
		kfree(tmp);
		return -ENODEV;
	}
	req->next = droid_lkm_devtmpfs_requests;
	droid_lkm_devtmpfs_requests = req;
	spin_unlock(&droid_lkm_devtmpfs_req_lock);

	wake_up_process(droid_lkm_devtmpfs_thread);
	wait_for_completion(&req->done);

	kfree(tmp);

	return req->err;
}

static int droid_lkm_devtmpfs_create_node(struct device *dev)
{
	const char *tmp = NULL;
	struct droid_lkm_devtmpfs_req req;

	if (!droid_lkm_devtmpfs_thread)
		return 0;

	req.mode = 0;
	req.uid = GLOBAL_ROOT_UID;
	req.gid = GLOBAL_ROOT_GID;
	req.name = devtmpfs_call_device_get_devnode(dev, &req.mode, &req.uid,
						    &req.gid, &tmp);
	if (!req.name)
		return -ENOMEM;

	if (req.mode == 0)
		req.mode = 0600;
	if (droid_lkm_devtmpfs_is_blockdev(dev))
		req.mode |= S_IFBLK;
	else
		req.mode |= S_IFCHR;

	req.dev = dev;

	return droid_lkm_devtmpfs_submit(&req, tmp);
}

static int droid_lkm_devtmpfs_delete_node(struct device *dev)
{
	const char *tmp = NULL;
	struct droid_lkm_devtmpfs_req req;

	if (!droid_lkm_devtmpfs_thread)
		return 0;

	req.name = devtmpfs_call_device_get_devnode(dev, NULL, NULL, NULL, &tmp);
	if (!req.name)
		return -ENOMEM;

	req.mode = 0;
	req.dev = dev;

	return droid_lkm_devtmpfs_submit(&req, tmp);
}

/* a request can still be queued after the unhook, so fail what is left */
static void droid_lkm_devtmpfs_drain(void)
{
	struct droid_lkm_devtmpfs_req *req, *next;

	spin_lock(&droid_lkm_devtmpfs_req_lock);
	req = droid_lkm_devtmpfs_requests;
	droid_lkm_devtmpfs_requests = NULL;
	spin_unlock(&droid_lkm_devtmpfs_req_lock);

	while (req) {
		next = req->next;
		req->err = -ENODEV;
		complete(&req->done);
		req = next;
	}
}

/* walk the name inside the internal mount, create dirs, return the leaf length and its parent */
static int droid_lkm_devtmpfs_parent(const char *name, struct dentry **parent_out,
				     const char **leaf_out)
{
	struct dentry *parent;
	const char *s = name;
	int err = 0;

	/* If the mount fails, mnt / mnt_root may be NULL; dget(NULL) would read NULL+0x98 and panic */
	if (!droid_lkm_devtmpfs_mnt) {
		droid_lkm_misc_err("devtmpfs: parent: mnt is NULL\n");
		return -ENODEV;
	}
	if (!droid_lkm_devtmpfs_mnt->mnt_root) {
		droid_lkm_misc_err("devtmpfs: parent: mnt_root is NULL (mnt=%px sb=%px)\n",
				   droid_lkm_devtmpfs_mnt, droid_lkm_devtmpfs_mnt->mnt_sb);
		return -ENODEV;
	}
	parent = dget(droid_lkm_devtmpfs_mnt->mnt_root);

	for (;;) {
		const char *slash = strchr(s, '/');
		int len = slash ? (int)(slash - s) : (int)strlen(s);
		struct dentry *next;

		if (!len) {
			err = -EINVAL;
			break;
		}

		if (!slash) {
			/* the last component is the caller's to create */
			*parent_out = parent;
			*leaf_out = s;
			return len;
		}

		inode_lock_nested(d_inode(parent), I_MUTEX_PARENT);
		next = devtmpfs_call_lookup_one_len(s, parent, len);
		if (IS_ERR(next)) {
			inode_unlock(d_inode(parent));
			err = PTR_ERR(next);
			break;
		}

		if (d_really_is_negative(next)) {
			err = devtmpfs_call_vfs_mkdir(&nop_mnt_idmap,
						      d_inode(parent), next,
						      0755);
			if (!err)
				/* mark as kernel-created inode */
				d_inode(next)->i_private = &droid_lkm_devtmpfs_thread;
		}
		inode_unlock(d_inode(parent));

		dput(parent);
		if (err) {
			dput(next);
			break;
		}

		parent = next;
		s = slash + 1;
	}

	dput(parent);

	return err;
}

static int droid_lkm_devtmpfs_handle_create(const char *nodename, umode_t mode,
					    kuid_t uid, kgid_t gid, struct device *dev)
{
	struct dentry *parent, *dentry;
	const char *leaf;
	int len, err;

	len = droid_lkm_devtmpfs_parent(nodename, &parent, &leaf);
	if (len < 0)
		return len;

	inode_lock_nested(d_inode(parent), I_MUTEX_PARENT);
	dentry = devtmpfs_call_lookup_one_len(leaf, parent, len);
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		goto out_unlock;
	}

	err = devtmpfs_call_vfs_mknod(&nop_mnt_idmap, d_inode(parent), dentry,
				      mode, dev->devt);
	if (!err) {
		struct iattr newattrs;

		newattrs.ia_mode = mode;
		newattrs.ia_uid = uid;
		newattrs.ia_gid = gid;
		newattrs.ia_valid = ATTR_MODE | ATTR_UID | ATTR_GID;
		/* notify_change wants the affected inode locked by its caller */
		inode_lock(d_inode(dentry));
		devtmpfs_call_notify_change(&nop_mnt_idmap, dentry, &newattrs,
					    NULL);
		inode_unlock(d_inode(dentry));

		/* mark as kernel-created inode */
		d_inode(dentry)->i_private = &droid_lkm_devtmpfs_thread;
		droid_lkm_devtmpfs_nodes++;
	}

	dput(dentry);
out_unlock:
	inode_unlock(d_inode(parent));
	dput(parent);

	return err;
}

/* remove the dirs a node left behind, consumes the reference handed in */
static void droid_lkm_devtmpfs_prune(struct dentry *dir)
{
	struct dentry *root = droid_lkm_devtmpfs_mnt->mnt_root;

	while (dir && dir != root) {
		struct dentry *up;
		int err;

		if (!d_really_is_positive(dir) ||
		    d_inode(dir)->i_private != &droid_lkm_devtmpfs_thread)
			break;

		up = devtmpfs_call_dget_parent(dir);
		inode_lock_nested(d_inode(up), I_MUTEX_PARENT);
		err = devtmpfs_call_vfs_rmdir(&nop_mnt_idmap, d_inode(up), dir);
		inode_unlock(d_inode(up));

		dput(dir);
		dir = up;
		if (err)
			break;
	}

	dput(dir);
}

static int droid_lkm_devtmpfs_mynode(struct device *dev, struct inode *inode,
				     struct kstat *stat)
{
	/* did we create it */
	if (inode->i_private != &droid_lkm_devtmpfs_thread)
		return 0;

	/* does the dev_t match */
	if (droid_lkm_devtmpfs_is_blockdev(dev)) {
		if (!S_ISBLK(stat->mode))
			return 0;
	} else {
		if (!S_ISCHR(stat->mode))
			return 0;
	}

	if (stat->rdev != dev->devt)
		return 0;

	/* ours */
	return 1;
}

static int droid_lkm_devtmpfs_handle_remove(const char *nodename, struct device *dev)
{
	struct dentry *parent, *dentry;
	const char *leaf;
	int len, err, deleted = 0;

	len = droid_lkm_devtmpfs_parent(nodename, &parent, &leaf);
	if (len < 0)
		return len;

	inode_lock_nested(d_inode(parent), I_MUTEX_PARENT);
	dentry = devtmpfs_call_lookup_one_len(leaf, parent, len);
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		goto out_unlock;
	}

	if (d_really_is_positive(dentry)) {
		struct kstat stat;
		struct path p = { .mnt = droid_lkm_devtmpfs_mnt, .dentry = dentry };

		err = devtmpfs_call_vfs_getattr(&p, &stat,
						STATX_TYPE | STATX_MODE,
						AT_STATX_SYNC_AS_STAT);
		if (!err && droid_lkm_devtmpfs_mynode(dev, d_inode(dentry), &stat)) {
			struct iattr newattrs;

			/*
			 * before unlinking this node, reset permissions
			 * of possible references like hardlinks
			 */
			newattrs.ia_uid = GLOBAL_ROOT_UID;
			newattrs.ia_gid = GLOBAL_ROOT_GID;
			newattrs.ia_mode = stat.mode & ~0777;
			newattrs.ia_valid = ATTR_UID | ATTR_GID | ATTR_MODE;
			inode_lock(d_inode(dentry));
			devtmpfs_call_notify_change(&nop_mnt_idmap, dentry,
						    &newattrs, NULL);
			inode_unlock(d_inode(dentry));

			err = devtmpfs_call_vfs_unlink(&nop_mnt_idmap,
						       d_inode(parent), dentry,
						       NULL);
			if (!err || err == -ENOENT) {
				deleted = 1;
				droid_lkm_devtmpfs_nodes--;
			}
		}
	} else {
		err = -ENOENT;
	}

	dput(dentry);
out_unlock:
	inode_unlock(d_inode(parent));

	if (deleted && strchr(nodename, '/'))
		droid_lkm_devtmpfs_prune(parent);
	else
		dput(parent);

	return err;
}

static int droid_lkm_devtmpfs_handle(const char *name, umode_t mode, kuid_t uid,
				     kgid_t gid, struct device *dev)
{
	if (mode)
		return droid_lkm_devtmpfs_handle_create(name, mode, uid, gid, dev);

	return droid_lkm_devtmpfs_handle_remove(name, dev);
}

static int droid_lkm_devtmpfs_thread_fn(void *p)
{
	if (!droid_lkm_devtmpfs_mnt || !droid_lkm_devtmpfs_mnt->mnt_root) {
		droid_lkm_misc_err("devtmpfs: no usable mount, thread exit\n");
		return 0;
	}
	while (!kthread_should_stop()) {
		spin_lock(&droid_lkm_devtmpfs_req_lock);
		while (droid_lkm_devtmpfs_requests) {
			struct droid_lkm_devtmpfs_req *req = droid_lkm_devtmpfs_requests;

			droid_lkm_devtmpfs_requests = NULL;
			spin_unlock(&droid_lkm_devtmpfs_req_lock);
			while (req) {
				struct droid_lkm_devtmpfs_req *next = req->next;

				req->err = droid_lkm_devtmpfs_handle(req->name, req->mode,
								     req->uid, req->gid,
								     req->dev);
				complete(&req->done);
				req = next;
			}
			spin_lock(&droid_lkm_devtmpfs_req_lock);
		}
		__set_current_state(TASK_INTERRUPTIBLE);
		spin_unlock(&droid_lkm_devtmpfs_req_lock);
		schedule();
	}

	return 0;
}

/* devices registered before this module loaded, refs taken under the kset lock */
static void droid_lkm_devtmpfs_populate(void)
{
	struct kobject *kobj;
	unsigned int count = 0, i = 0;
	struct device **devs;

	if (!droid_lkm_devtmpfs_ks.devices_kset)
		return;

	spin_lock(&droid_lkm_devtmpfs_ks.devices_kset->list_lock);
	list_for_each_entry(kobj, &droid_lkm_devtmpfs_ks.devices_kset->list, entry)
		count++;
	spin_unlock(&droid_lkm_devtmpfs_ks.devices_kset->list_lock);

	if (!count)
		return;

	devs = kcalloc(count, sizeof(*devs), GFP_KERNEL);
	if (!devs)
		return;

	spin_lock(&droid_lkm_devtmpfs_ks.devices_kset->list_lock);
	list_for_each_entry(kobj, &droid_lkm_devtmpfs_ks.devices_kset->list, entry) {
		if (i == count)
			break;
		devs[i] = get_device(kobj_to_dev(kobj));
		if (devs[i])
			i++;
	}
	spin_unlock(&droid_lkm_devtmpfs_ks.devices_kset->list_lock);

	while (i--) {
		if (MAJOR(devs[i]->devt))
			droid_lkm_devtmpfs_create_node(devs[i]);
		put_device(devs[i]);
	}

	kfree(devs);
}

__nocfi noinline int droid_lkm_devtmpfs_device_add(struct device *dev)
{
	int ret;

	if (!droid_lkm_devtmpfs_add_orig)
		return -ENODEV;

	ret = droid_lkm_devtmpfs_add_orig(dev);
	if (!ret && dev && MAJOR(dev->devt))
		droid_lkm_devtmpfs_create_node(dev);

	return ret;
}

__nocfi noinline void droid_lkm_devtmpfs_device_del(struct device *dev)
{
	if (!droid_lkm_devtmpfs_del_orig)
		return;

	droid_lkm_devtmpfs_del_orig(dev);
	if (dev && MAJOR(dev->devt))
		droid_lkm_devtmpfs_delete_node(dev);
}

static int droid_lkm_devtmpfs_resolve(void)
{
	struct {
		const char *name;
		void **slot;
	} syms[] = {
		{ "vfs_kern_mount",	(void **)&droid_lkm_devtmpfs_ks.vfs_kern_mount },
		{ "register_filesystem", (void **)&droid_lkm_devtmpfs_ks.register_filesystem },
		{ "unregister_filesystem", (void **)&droid_lkm_devtmpfs_ks.unregister_filesystem },
		{ "reconfigure_single",	(void **)&droid_lkm_devtmpfs_ks.reconfigure_single },
		{ "deactivate_locked_super", (void **)&droid_lkm_devtmpfs_ks.deactivate_locked_super },
		{ "kern_unmount",	(void **)&droid_lkm_devtmpfs_ks.kern_unmount },
		{ "shmem_init_fs_context", (void **)&droid_lkm_devtmpfs_ks.shmem_init_fs_context },
		{ "kill_litter_super",	(void **)&droid_lkm_devtmpfs_ks.kill_litter_super },
		{ "lookup_one_len",	(void **)&droid_lkm_devtmpfs_ks.lookup_one_len },
		{ "dget_parent",	(void **)&droid_lkm_devtmpfs_ks.dget_parent },
		{ "vfs_mknod",		(void **)&droid_lkm_devtmpfs_ks.vfs_mknod },
		{ "vfs_mkdir",		(void **)&droid_lkm_devtmpfs_ks.vfs_mkdir },
		{ "notify_change",	(void **)&droid_lkm_devtmpfs_ks.notify_change },
		{ "vfs_unlink",		(void **)&droid_lkm_devtmpfs_ks.vfs_unlink },
		{ "vfs_rmdir",		(void **)&droid_lkm_devtmpfs_ks.vfs_rmdir },
		{ "vfs_getattr",	(void **)&droid_lkm_devtmpfs_ks.vfs_getattr },
		{ "device_get_devnode",	(void **)&droid_lkm_devtmpfs_ks.device_get_devnode },
		{ "block_class",	(void **)&droid_lkm_devtmpfs_ks.block_class },
	};
	unsigned long devices_kset;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(syms); i++) {
		*syms[i].slot = (void *)droid_lkm_misc_sym(syms[i].name);
		if (!*syms[i].slot) {
			droid_lkm_misc_warn("devtmpfs: %s not found\n", syms[i].name);
			droid_lkm_misc_report("devtmpfs", "unsupported", syms[i].name);
			return -ENOENT;
		}
	}

	/* devices_kset is a pointer, the lookup returns its address, no kset means no walk */
	devices_kset = droid_lkm_misc_sym("devices_kset");
	if (!devices_kset ||
	    droid_lkm_misc_read(&droid_lkm_devtmpfs_ks.devices_kset,
				(void *)devices_kset,
				sizeof(droid_lkm_devtmpfs_ks.devices_kset)) ||
	    !droid_lkm_devtmpfs_ks.devices_kset) {
		droid_lkm_misc_warn("devtmpfs: devices_kset unusable\n");
		droid_lkm_misc_report("devtmpfs", "unsupported", "devices_kset");
		return -ENOENT;
	}

	return 0;
}

/* Probe mode that only mounts, prints and unmounts: no filesystem registration, thread or device_add hook */
/* Whether to create nodes automatically with the thread and device_add hook. Off by default:
 * that path needs exact dentry/inode offsets and crashes on kernels not built from the same DDK source;
 * when off, only the filesystem is registered (verified to work) and userspace creates nodes with mknod. */
static bool droid_lkm_devtmpfs_hook_enable;
module_param_named(devtmpfs_hook, droid_lkm_devtmpfs_hook_enable, bool, 0444);
MODULE_PARM_DESC(devtmpfs_hook, "enable thread + device_add hook to auto-create nodes (may crash on mismatched kernel)");

#ifdef DROID_COMPONENT_BUILD
/*
 * Once merged into droidspaces_core, the default is the safest probe=2 (register the filesystem only).
 * probe=0, with its kthread and device_add/device_del inline hooks, may hang early
 * boot; service.sh still passes devtmpfs_probe=2 explicitly.
 */
static int droid_lkm_devtmpfs_probe_only = 2;
#else
static int droid_lkm_devtmpfs_probe_only;
#endif
module_param_named(devtmpfs_probe, droid_lkm_devtmpfs_probe_only, int, 0444);
MODULE_PARM_DESC(devtmpfs_probe, "1=mount+print+unmount; 2=mount+register filesystem only (no thread/hook)");

static inline bool droid_lkm_devtmpfs_ptr_ok(const void *p)
{
	unsigned long v = (unsigned long)p;
	if (!v)
		return false;
	if (IS_ERR((void *)v))
		return false;
	/* arm64 kernel addresses start at 0xffff000000000000 */
	return v >= 0xffff000000000000UL;
}

int droid_lkm_misc_devtmpfs_init(void)
{
	char opts[] = "mode=0755";
	char detail[64];
	int err;

	err = droid_lkm_devtmpfs_resolve();
	if (err)
		return err;

	/*
	 * Strict-kCFI safe: droid_lkm_devtmpfs_internal_type uses local module
	 * callbacks compiled with kCFI type hashes (which forward through
	 * __nocfi helpers). No hk_cfi_bypass() is ever needed — kernel-wide
	 * kCFI enforcement remains 100% intact.
	 */
	droid_lkm_devtmpfs_mnt = droid_lkm_devtmpfs_mount(
		&droid_lkm_devtmpfs_internal_type, 0, "devtmpfs", opts);
	if (IS_ERR_OR_NULL(droid_lkm_devtmpfs_mnt)) {
		err = IS_ERR(droid_lkm_devtmpfs_mnt) ? PTR_ERR(droid_lkm_devtmpfs_mnt) : -ENOMEM;
		droid_lkm_devtmpfs_mnt = NULL;
		droid_lkm_misc_err("devtmpfs: internal mount failed: %d\n", err);
		droid_lkm_misc_report("devtmpfs", "unsupported", "internal mount failed");
		return err;
	}

	/*
	 * vfs_kern_mount(..., flags=0) leaves MNT_INTERNAL clear on mnt_flags,
	 * causing kern_unmount() from a user task (rmmod) to defer __cleanup_mnt
	 * -> deactivate_locked_super() via TWA_RESUME task_work until AFTER
	 * sys_delete_module() has already unmapped droid_lkm_devtmpfs_internal_type.
	 * Setting MNT_INTERNAL forces synchronous cleanup_mnt() teardown during
	 * module_exit without altering sb->s_flags (no SB_KERNMOUNT SELinux drift).
	 */
	droid_lkm_devtmpfs_mnt->mnt_flags |= MNT_INTERNAL;

	droid_lkm_misc_info("devtmpfs: mount ok mnt=%px (strict kCFI intact)\n", droid_lkm_devtmpfs_mnt);

	if (droid_lkm_devtmpfs_probe_only == 1) {
		droid_lkm_misc_info("devtmpfs: PROBE root=%px sb=%px (probe only, unmount now)\n",
				    droid_lkm_devtmpfs_mnt->mnt_root,
				    droid_lkm_devtmpfs_mnt->mnt_sb);
		devtmpfs_call_kern_unmount(droid_lkm_devtmpfs_mnt);
		droid_lkm_devtmpfs_mnt = NULL;
		droid_lkm_misc_info("devtmpfs: PROBE done, unmounted, nothing installed\n");
		return 0;
	}

	if (droid_lkm_devtmpfs_probe_only == 2) {
		devtmpfs_call_kern_unmount(droid_lkm_devtmpfs_mnt);
		droid_lkm_devtmpfs_mnt = NULL;
		err = droid_lkm_devtmpfs_register(&droid_lkm_devtmpfs_probe2_type);
		if (err) {
			droid_lkm_misc_err("devtmpfs: PROBE2 register failed: %d\n", err);
			return err;
		}
		droid_lkm_devtmpfs_active_type = &droid_lkm_devtmpfs_probe2_type;
		droid_lkm_devtmpfs_registered = true;
		droid_lkm_misc_info("devtmpfs: PROBE2 registered as \"devtmpfs\" (no thread, no hook, kCFI intact)\n");
		return 0;
	}

	if (!droid_lkm_devtmpfs_ptr_ok(droid_lkm_devtmpfs_mnt->mnt_root)) {
		droid_lkm_misc_err("devtmpfs: mnt_root invalid (%px), abort without crash\n",
				   droid_lkm_devtmpfs_mnt->mnt_root);
		devtmpfs_call_kern_unmount(droid_lkm_devtmpfs_mnt);
		droid_lkm_devtmpfs_mnt = NULL;
		droid_lkm_misc_report("devtmpfs", "unsupported", "bad mnt_root");
		return -EINVAL;
	}
	droid_lkm_misc_info("devtmpfs: root ok (%px), continuing\n", droid_lkm_devtmpfs_mnt->mnt_root);

	err = droid_lkm_devtmpfs_register(&droid_lkm_devtmpfs_type);
	if (err) {
		droid_lkm_misc_err("devtmpfs: register failed: %d\n", err);
		droid_lkm_misc_report("devtmpfs", "unsupported", "register failed");
		goto out_unmount;
	}
	droid_lkm_devtmpfs_active_type = &droid_lkm_devtmpfs_type;
	droid_lkm_devtmpfs_registered = true;

	if (!droid_lkm_devtmpfs_hook_enable) {
		droid_lkm_misc_info("devtmpfs: registered only (hook off). mount -t devtmpfs works; nodes need userland mknod\n");
		return 0;
	}

	droid_lkm_devtmpfs_thread = kthread_run(droid_lkm_devtmpfs_thread_fn, NULL,
						"ddevtmpfs");
	if (IS_ERR(droid_lkm_devtmpfs_thread)) {
		err = PTR_ERR(droid_lkm_devtmpfs_thread);
		droid_lkm_devtmpfs_thread = NULL;
		droid_lkm_misc_err("devtmpfs: no thread: %d\n", err);
		droid_lkm_misc_report("devtmpfs", "unsupported", "no thread");
		goto out_unregister;
	}

	/* Two-phase inline install: publish *_orig BEFORE patching target entry. */
	{
		unsigned long add_addr = hk_resolve("device_add");
		unsigned long del_addr = hk_resolve("device_del");

		if (!add_addr) {
			err = -ENOENT;
			droid_lkm_misc_warn("devtmpfs: resolve device_add failed\n");
			goto out_stop;
		}
		err = hk_inline_hook_addr_pre(&droid_lkm_devtmpfs_add_hook, "device_add",
					      add_addr, (unsigned long)droid_lkm_devtmpfs_device_add);
		if (err) {
			droid_lkm_misc_warn("devtmpfs: hook device_add pre failed: %d\n", err);
			droid_lkm_misc_report("devtmpfs", "unsupported", "device_add hook failed");
			goto out_stop;
		}
		WRITE_ONCE(droid_lkm_devtmpfs_add_orig, (void *)droid_lkm_devtmpfs_add_hook.orig);
		smp_wmb();
		err = hk_inline_commit(&droid_lkm_devtmpfs_add_hook);
		if (err) {
			WRITE_ONCE(droid_lkm_devtmpfs_add_orig, NULL);
			hk_inline_abort(&droid_lkm_devtmpfs_add_hook);
			droid_lkm_misc_warn("devtmpfs: hook device_add commit failed: %d\n", err);
			goto out_stop;
		}

		if (!del_addr) {
			err = -ENOENT;
			droid_lkm_misc_warn("devtmpfs: resolve device_del failed\n");
			goto out_unhook_add;
		}
		err = hk_inline_hook_addr_pre(&droid_lkm_devtmpfs_del_hook, "device_del",
					      del_addr, (unsigned long)droid_lkm_devtmpfs_device_del);
		if (err) {
			droid_lkm_misc_warn("devtmpfs: hook device_del pre failed: %d\n", err);
			droid_lkm_misc_report("devtmpfs", "unsupported", "device_del hook failed");
			goto out_unhook_add;
		}
		WRITE_ONCE(droid_lkm_devtmpfs_del_orig, (void *)droid_lkm_devtmpfs_del_hook.orig);
		smp_wmb();
		err = hk_inline_commit(&droid_lkm_devtmpfs_del_hook);
		if (err) {
			WRITE_ONCE(droid_lkm_devtmpfs_del_orig, NULL);
			hk_inline_abort(&droid_lkm_devtmpfs_del_hook);
			droid_lkm_misc_warn("devtmpfs: hook device_del commit failed: %d\n", err);
			goto out_unhook_add;
		}
	}

	droid_lkm_devtmpfs_populate();

	scnprintf(detail, sizeof(detail), "%lu nodes, fs registered",
		  droid_lkm_devtmpfs_nodes);
	droid_lkm_misc_report("devtmpfs", "ready", detail);
	droid_lkm_misc_info("devtmpfs ready: %lu nodes\n", droid_lkm_devtmpfs_nodes);

	return 0;

out_unhook_add:
	hk_inline_unhook(&droid_lkm_devtmpfs_add_hook);
	droid_lkm_devtmpfs_add_orig = NULL;
out_stop:
	kthread_stop(droid_lkm_devtmpfs_thread);
	droid_lkm_devtmpfs_thread = NULL;
out_unmount:
	if (droid_lkm_devtmpfs_mnt) {
		devtmpfs_call_kern_unmount(droid_lkm_devtmpfs_mnt);
		droid_lkm_devtmpfs_mnt = NULL;
	}
out_unregister:
	if (droid_lkm_devtmpfs_registered && droid_lkm_devtmpfs_active_type) {
		droid_lkm_devtmpfs_unregister(droid_lkm_devtmpfs_active_type);
		droid_lkm_devtmpfs_active_type = NULL;
		droid_lkm_devtmpfs_registered = false;
	}
	return err;
}

/* drop the internal mount so the superblock can die and release the module ref */
int droid_lkm_misc_devtmpfs_release(void)
{
	if (!droid_lkm_devtmpfs_mnt && !droid_lkm_devtmpfs_registered) {
		droid_lkm_misc_report("devtmpfs", "released", "already released");
		return 0;
	}

	if (droid_lkm_devtmpfs_del_orig) {
		hk_inline_unhook(&droid_lkm_devtmpfs_del_hook);
		droid_lkm_devtmpfs_del_orig = NULL;
	}
	if (droid_lkm_devtmpfs_add_orig) {
		hk_inline_unhook(&droid_lkm_devtmpfs_add_hook);
		droid_lkm_devtmpfs_add_orig = NULL;
	}

	mutex_lock(&droid_lkm_devtmpfs_lock);

	if (droid_lkm_devtmpfs_thread) {
		struct task_struct *thread = droid_lkm_devtmpfs_thread;

		/* clear first, submit() must not queue behind a dead thread */
		droid_lkm_devtmpfs_thread = NULL;
		kthread_stop(thread);
		droid_lkm_devtmpfs_drain();
	}

	/*
	 * The order matters: drop the internal mount first so the super_block can die,
	 * then remove the type from the global list. The other way round, the type is off the list while sb->s_type
	 * still points to it, and any open in between may hit a half torn down state
	 */
	if (droid_lkm_devtmpfs_mnt) {
		struct super_block *s = droid_lkm_devtmpfs_mnt->mnt_sb;
		int act = atomic_read(&s->s_active);

		/*
		 * While a container still mounts this filesystem, dropping the internal mount does not kill the sb: the container
		 * still holds a reference and s_type still points into module memory. Any open after a successful rmmod
		 * would read the dangling owner in vfs_open and panic the system. Refuse here
		 * so that rmmod fails on a non-zero module refcount. The baseline is 1 (the internal mount)
		 */
		if (act > 1) {
			mutex_unlock(&droid_lkm_devtmpfs_lock);
			droid_lkm_misc_warn("devtmpfs: still mounted (s_active=%d), refusing release; stop the container first\n",
					    act);
			return -EBUSY;
		}

		devtmpfs_call_kern_unmount(droid_lkm_devtmpfs_mnt);
		droid_lkm_devtmpfs_mnt = NULL;
	}

	if (droid_lkm_devtmpfs_registered && droid_lkm_devtmpfs_active_type) {
		int err = droid_lkm_devtmpfs_unregister(droid_lkm_devtmpfs_active_type);

		if (err) {
			mutex_unlock(&droid_lkm_devtmpfs_lock);
			droid_lkm_misc_warn("devtmpfs: unregister busy: %d, refusing release\n", err);
			return -EBUSY;
		}
		droid_lkm_devtmpfs_active_type = NULL;
		droid_lkm_devtmpfs_registered = false;
	}

	/*
	 * Let get_fs_type()/mount calls still in the RCU read side finish before returning.
	 * If an sb is still alive afterwards, the module refcount blocks rmmod (EBUSY)
	 * instead of letting rmmod succeed and leave s_type dangling
	 */
	synchronize_rcu();

	mutex_unlock(&droid_lkm_devtmpfs_lock);

	droid_lkm_misc_report("devtmpfs", "released", "internal mount dropped");
	droid_lkm_misc_info("devtmpfs released\n");

	return 0;
}

void droid_lkm_misc_devtmpfs_exit(void)
{
	int err;

	if (droid_lkm_devtmpfs_del_orig) {
		hk_inline_unhook(&droid_lkm_devtmpfs_del_hook);
		droid_lkm_devtmpfs_del_orig = NULL;
	}
	if (droid_lkm_devtmpfs_add_orig) {
		hk_inline_unhook(&droid_lkm_devtmpfs_add_hook);
		droid_lkm_devtmpfs_add_orig = NULL;
	}

	mutex_lock(&droid_lkm_devtmpfs_lock);

	if (droid_lkm_devtmpfs_thread) {
		struct task_struct *thread = droid_lkm_devtmpfs_thread;

		/* clear it first: submit() must not queue behind a dead thread */
		droid_lkm_devtmpfs_thread = NULL;
		kthread_stop(thread);
		droid_lkm_devtmpfs_drain();
	}

	if (droid_lkm_devtmpfs_registered && droid_lkm_devtmpfs_active_type) {
		/* reaching exit means no mount is left, this only reports a never registered type */
		err = droid_lkm_devtmpfs_unregister(droid_lkm_devtmpfs_active_type);
		if (err)
			droid_lkm_misc_warn("devtmpfs: unregister: %d\n", err);
		droid_lkm_devtmpfs_active_type = NULL;
		droid_lkm_devtmpfs_registered = false;
	}

	if (droid_lkm_devtmpfs_mnt) {
		devtmpfs_call_kern_unmount(droid_lkm_devtmpfs_mnt);
		droid_lkm_devtmpfs_mnt = NULL;
	}

	mutex_unlock(&droid_lkm_devtmpfs_lock);
}
