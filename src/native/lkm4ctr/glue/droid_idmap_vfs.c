// SPDX-License-Identifier: GPL-2.0
/*
 * droid_idmap_vfs.c - idmapped mount support for the vendored userns core.
 *
 * Kernels built without CONFIG_USER_NS compile get_user_ns() to
 * &init_user_ns and make_kuid()/from_kuid() to identity stubs.  mount_setattr
 * with MOUNT_ATTR_IDMAP therefore fails EINVAL (kattr->mnt_userns ==
 * fs_userns) and the VFS helpers that would apply the mapping are identity
 * functions.  This file fills both gaps for 6.0..6.2 kernels that run the
 * vendored user namespace core:
 *
 *   - hook __arm64_sys_mount_setattr and handle the IDMAP case for detached
 *     open_tree() clones with a vendored user namespace fd;
 *   - hook the out-of-line VFS identity conversion points used by f2fs and
 *     other block filesystems (generic_fillattr, generic_permission,
 *     inode_init_owner, inode_owner_or_capable, setattr_prepare,
 *     setattr_copy, chown_common) and map ids through vns_make_kuid()/
 *     vns_from_kuid() when mnt_userns is a vendored namespace.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/version.h>
#include <uapi/linux/mount.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/lockdep.h>
#include <linux/capability.h>
#include <linux/security.h>
#include <linux/cred.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
#include <linux/mnt_idmapping.h>
#endif
#include <linux/ns_common.h>
#include <linux/proc_ns.h>
#include <linux/sched.h>
#include <linux/mm.h>

#include "../vendor/vendor_kernel.h"
#include "shadow_hook.h"
#include "lkm4ctr_log.h"

#define DROID_IDMAP_VFS_TAG		"vendor_kernel"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0) && \
    LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
#define DROID_IDMAP_VFS_BUILT		1
#else
#define DROID_IDMAP_VFS_BUILT		0
#endif

#ifndef FS_ALLOW_IDMAP
#define FS_ALLOW_IDMAP			32
#endif

#ifndef MOUNT_ATTR_IDMAP
#define MOUNT_ATTR_IDMAP		0x00100000
#endif

#define DROID_MOUNT_ATTR_SUPPORTED	(MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | \
					 MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC | \
					 MOUNT_ATTR_IDMAP)

struct droid_mount_head {
	struct hlist_node	mnt_hash;
	void			*mnt_parent;
	struct dentry		*mnt_mountpoint;
	struct vfsmount		mnt;
};

#if DROID_IDMAP_VFS_BUILT
static bool droid_idmap_vfs_ready;
static bool droid_idmap_vfs_attempted;

static bool droid_idmap_inode_mapped(struct user_namespace *mnt_userns,
				     struct inode *inode)
{
	struct user_namespace *fs_userns;

	if (!mnt_userns || mnt_userns == vns_real_init_user_ns)
		return false;
	if (!vns_user_ns_is_vendored(mnt_userns))
		return false;
	fs_userns = inode->i_sb->s_user_ns;
	if (fs_userns && fs_userns != vns_real_init_user_ns &&
	    !vns_user_ns_is_vendored(fs_userns))
		return false;
	return true;
}

static bool droid_idmap_mapped(struct user_namespace *mnt_userns)
{
	if (!mnt_userns || mnt_userns == vns_real_init_user_ns)
		return false;
	return vns_user_ns_is_vendored(mnt_userns);
}

static kuid_t droid_idmap_kuid_to_mnt(struct user_namespace *mnt_userns,
				      struct user_namespace *fs_userns,
				      kuid_t kuid)
{
	uid_t uid;

	if (!fs_userns || fs_userns == vns_real_init_user_ns)
		uid = __kuid_val(kuid);
	else
		uid = vns_from_kuid(fs_userns, kuid);
	if (uid == (uid_t)-1)
		return INVALID_UID;
	return vns_make_kuid(mnt_userns, uid);
}

static kgid_t droid_idmap_kgid_to_mnt(struct user_namespace *mnt_userns,
				      struct user_namespace *fs_userns,
				      kgid_t kgid)
{
	gid_t gid;

	if (!fs_userns || fs_userns == vns_real_init_user_ns)
		gid = __kgid_val(kgid);
	else
		gid = vns_from_kgid(fs_userns, kgid);
	if (gid == (gid_t)-1)
		return INVALID_GID;
	return vns_make_kgid(mnt_userns, gid);
}

static kuid_t droid_idmap_kuid_to_fs(struct user_namespace *mnt_userns,
				     struct user_namespace *fs_userns,
				     kuid_t kuid)
{
	uid_t uid = vns_from_kuid(mnt_userns, kuid);

	if (uid == (uid_t)-1)
		return INVALID_UID;
	if (!fs_userns || fs_userns == vns_real_init_user_ns)
		return KUIDT_INIT(uid);
	return vns_make_kuid(fs_userns, uid);
}

static kgid_t droid_idmap_kgid_to_fs(struct user_namespace *mnt_userns,
				     struct user_namespace *fs_userns,
				     kgid_t kgid)
{
	gid_t gid = vns_from_kgid(mnt_userns, kgid);

	if (gid == (gid_t)-1)
		return INVALID_GID;
	if (!fs_userns || fs_userns == vns_real_init_user_ns)
		return KGIDT_INIT(gid);
	return vns_make_kgid(fs_userns, gid);
}

static bool droid_idmap_has_mapping_in(struct user_namespace *ns, kuid_t kuid)
{
	if (!ns || ns == vns_real_init_user_ns)
		return uid_valid(kuid);
	return vns_from_kuid(ns, kuid) != (uid_t)-1;
}

static bool droid_idmap_gid_has_mapping_in(struct user_namespace *ns, kgid_t kgid)
{
	if (!ns || ns == vns_real_init_user_ns)
		return gid_valid(kgid);
	return vns_from_kgid(ns, kgid) != (gid_t)-1;
}

static bool droid_idmap_capable_wrt_inode(struct user_namespace *mnt_userns,
					  const struct inode *inode, int cap)
{
	struct user_namespace *ns = current_user_ns();
	struct user_namespace *fs_userns = inode->i_sb->s_user_ns;
	kuid_t uid;
	kgid_t gid;

	uid = droid_idmap_kuid_to_mnt(mnt_userns, fs_userns, inode->i_uid);
	gid = droid_idmap_kgid_to_mnt(mnt_userns, fs_userns, inode->i_gid);
	if (!droid_idmap_has_mapping_in(ns, uid) ||
	    !droid_idmap_gid_has_mapping_in(ns, gid))
		return false;
	return ns_capable(ns, cap);
}

static bool droid_idmap_gid_in_group(struct user_namespace *mnt_userns,
				     struct inode *inode, kgid_t *mapped)
{
	kgid_t gid = droid_idmap_kgid_to_mnt(mnt_userns, inode->i_sb->s_user_ns,
					     inode->i_gid);

	if (!gid_valid(gid))
		return false;
	if (mapped)
		*mapped = gid;
	return gid_eq(current_fsgid(), gid) || in_group_p(gid);
}

/* ---- VFS hook targets ---- */

static void (*real_generic_fillattr)(struct user_namespace *, struct inode *,
				     struct kstat *);
static int (*real_generic_permission)(struct user_namespace *, struct inode *,
				      int);
static bool (*real_inode_owner_or_capable)(struct user_namespace *,
					   const struct inode *);
static int (*real_inode_permission)(struct user_namespace *, struct inode *,
				    int);
static void (*real_inode_init_owner)(struct user_namespace *, struct inode *,
				     const struct inode *, umode_t);
static int (*real_setattr_prepare)(struct user_namespace *, struct dentry *,
				   struct iattr *);
static void (*real_setattr_copy)(struct user_namespace *, struct inode *,
				 const struct iattr *);
static int (*real_chown_common)(const struct path *, uid_t, gid_t);
static long (*real_mount_setattr)(const struct pt_regs *);
static bool (*droid_proc_ns_file_fn)(const struct file *);
static struct file *(*droid_fget_raw_fn)(unsigned int);
static int (*droid_security_inode_killpriv_fn)(struct user_namespace *,
					       struct dentry *);
static int (*droid_security_inode_permission_fn)(struct inode *, int);
static int (*droid_inode_newsize_ok_fn)(const struct inode *, loff_t);
static int (*droid_notify_change_fn)(struct user_namespace *, struct dentry *,
				     struct iattr *, struct inode **);
static int (*droid_break_lease_fn)(struct inode *, unsigned int, unsigned int);

/*
 * __nocfi: these helpers are resolved by name and called indirectly; keep
 * them out of the function-pointer CFI checks on legacy Clang CFI kernels.
 */
static int __nocfi droid_inode_newsize_ok_call(const struct inode *inode,
					       loff_t size)
{
	return droid_inode_newsize_ok_fn(inode, size);
}

static int __nocfi droid_notify_change_call(struct user_namespace *mnt_userns,
					    struct dentry *dentry,
					    struct iattr *attr,
					    struct inode **delegated_inode)
{
	return droid_notify_change_fn(mnt_userns, dentry, attr,
				      delegated_inode);
}

static int __nocfi droid_break_lease_call(struct inode *inode,
					 unsigned int type,
					 unsigned int flags)
{
	return droid_break_lease_fn(inode, type, flags);
}

static void droid_hook_generic_fillattr(struct user_namespace *mnt_userns,
					struct inode *inode,
					struct kstat *stat)
{
	if (!droid_idmap_inode_mapped(mnt_userns, inode)) {
		real_generic_fillattr(mnt_userns, inode, stat);
		return;
	}

	stat->dev = inode->i_sb->s_dev;
	stat->ino = inode->i_ino;
	stat->mode = inode->i_mode;
	stat->nlink = inode->i_nlink;
	stat->uid = droid_idmap_kuid_to_mnt(mnt_userns, inode->i_sb->s_user_ns,
					    inode->i_uid);
	stat->gid = droid_idmap_kgid_to_mnt(mnt_userns, inode->i_sb->s_user_ns,
					    inode->i_gid);
	stat->rdev = inode->i_rdev;
	stat->size = i_size_read(inode);
	stat->atime = inode->i_atime;
	stat->mtime = inode->i_mtime;
	stat->ctime = inode->i_ctime;
	stat->blksize = i_blocksize(inode);
	stat->blocks = inode->i_blocks;
}

static int droid_idmap_permission(struct user_namespace *mnt_userns,
				  struct inode *inode, int mask)
{
	kuid_t i_uid;
	kgid_t i_gid;
	unsigned int mode = inode->i_mode;
	struct user_namespace *fs_userns = inode->i_sb->s_user_ns;

	i_uid = droid_idmap_kuid_to_mnt(mnt_userns, fs_userns, inode->i_uid);
	i_gid = droid_idmap_kgid_to_mnt(mnt_userns, fs_userns, inode->i_gid);

	if ((mask & MAY_WRITE) && (!uid_valid(i_uid) || !gid_valid(i_gid)))
		return -EACCES;

	if (uid_valid(i_uid) && uid_eq(current_fsuid(), i_uid))
		mode >>= 6;
	else if (gid_valid(i_gid) &&
		 (gid_eq(current_fsgid(), i_gid) || in_group_p(i_gid)))
		mode >>= 3;

	if ((mask & ~mode & (MAY_READ | MAY_WRITE | MAY_EXEC)) == 0)
		return 0;

	if (S_ISDIR(inode->i_mode)) {
		if (!(mask & MAY_WRITE) &&
		    droid_idmap_capable_wrt_inode(mnt_userns, inode,
						  CAP_DAC_READ_SEARCH))
			return 0;
		if (droid_idmap_capable_wrt_inode(mnt_userns, inode,
						  CAP_DAC_OVERRIDE))
			return 0;
		return -EACCES;
	}

	mask &= MAY_READ | MAY_WRITE | MAY_EXEC;
	if (mask == MAY_READ &&
	    droid_idmap_capable_wrt_inode(mnt_userns, inode,
					  CAP_DAC_READ_SEARCH))
		return 0;
	if (!(mask & MAY_EXEC) || (inode->i_mode & S_IXUGO)) {
		if (droid_idmap_capable_wrt_inode(mnt_userns, inode,
						  CAP_DAC_OVERRIDE))
			return 0;
	}
	return -EACCES;
}

static int droid_hook_generic_permission(struct user_namespace *mnt_userns,
					 struct inode *inode, int mask)
{
	if (!droid_idmap_inode_mapped(mnt_userns, inode))
		return real_generic_permission(mnt_userns, inode, mask);
	return droid_idmap_permission(mnt_userns, inode, mask);
}

/*
 * generic_permission() is inlined into inode_permission() by the GKI LTO
 * build, so the generic_permission hook alone is not reached from path
 * lookup.  Hook the out-of-line inode_permission() and do the mapped checks
 * here for idmapped mounts.
 */
static int droid_hook_inode_permission(struct user_namespace *mnt_userns,
				       struct inode *inode, int mask)
{
	int ret;

	if (!droid_idmap_inode_mapped(mnt_userns, inode))
		return real_inode_permission(mnt_userns, inode, mask);

	if (unlikely(mask & MAY_WRITE)) {
		umode_t mode = inode->i_mode;
		kuid_t uid = droid_idmap_kuid_to_mnt(mnt_userns,
						     inode->i_sb->s_user_ns,
						     inode->i_uid);
		kgid_t gid = droid_idmap_kgid_to_mnt(mnt_userns,
						     inode->i_sb->s_user_ns,
						     inode->i_gid);

		if (sb_rdonly(inode->i_sb) &&
		    (S_ISREG(mode) || S_ISDIR(mode) || S_ISLNK(mode)))
			return -EROFS;
		if (IS_IMMUTABLE(inode))
			return -EPERM;
		if (!uid_valid(uid) || !gid_valid(gid))
			return -EACCES;
	}

	if (inode->i_op->permission)
		ret = inode->i_op->permission(mnt_userns, inode, mask);
	else
		ret = droid_idmap_permission(mnt_userns, inode, mask);
	if (ret)
		return ret;
	if (droid_security_inode_permission_fn)
		return droid_security_inode_permission_fn(inode, mask);
	return 0;
}

static bool droid_idmap_owner_or_capable(struct user_namespace *mnt_userns,
					 const struct inode *inode)
{
	kuid_t i_uid;
	struct user_namespace *ns = current_user_ns();

	i_uid = droid_idmap_kuid_to_mnt(mnt_userns, inode->i_sb->s_user_ns,
					inode->i_uid);
	if (uid_valid(i_uid) && uid_eq(current_fsuid(), i_uid))
		return true;
	if (!droid_idmap_has_mapping_in(ns, i_uid))
		return false;
	return ns_capable(ns, CAP_FOWNER);
}

static bool droid_hook_inode_owner_or_capable(struct user_namespace *mnt_userns,
					      const struct inode *inode)
{
	if (!droid_idmap_inode_mapped(mnt_userns, (struct inode *)inode))
		return real_inode_owner_or_capable(mnt_userns, inode);
	return droid_idmap_owner_or_capable(mnt_userns, inode);
}

static void droid_hook_inode_init_owner(struct user_namespace *mnt_userns,
					struct inode *inode,
					const struct inode *dir, umode_t mode)
{
	uid_t uid;
	gid_t gid;

	if (!droid_idmap_mapped(mnt_userns)) {
		real_inode_init_owner(mnt_userns, inode, dir, mode);
		return;
	}

	uid = vns_from_kuid(mnt_userns, current_fsuid());
	inode->i_uid = (uid == (uid_t)-1) ? INVALID_UID : KUIDT_INIT(uid);
	if (dir && (dir->i_mode & S_ISGID)) {
		inode->i_gid = dir->i_gid;
		if (S_ISDIR(mode))
			mode |= S_ISGID;
	} else {
		gid = vns_from_kgid(mnt_userns, current_fsgid());
		inode->i_gid = (gid == (gid_t)-1) ? INVALID_GID
						  : KGIDT_INIT(gid);
	}
	inode->i_mode = mode;
}

static bool droid_idmap_chown_ok(struct user_namespace *mnt_userns,
				 const struct inode *inode, vfsuid_t ia_vfsuid)
{
	struct user_namespace *fs_userns = inode->i_sb->s_user_ns;
	kuid_t i_kuid = droid_idmap_kuid_to_mnt(mnt_userns, fs_userns,
						inode->i_uid);
	vfsuid_t vfsuid = VFSUIDT_INIT(i_kuid);

	if (vfsuid_eq_kuid(vfsuid, current_fsuid()) &&
	    vfsuid_eq(ia_vfsuid, vfsuid))
		return true;
	if (droid_idmap_capable_wrt_inode(mnt_userns, inode, CAP_CHOWN))
		return true;
	if (!vfsuid_valid(vfsuid) &&
	    ns_capable(inode->i_sb->s_user_ns, CAP_CHOWN))
		return true;
	return false;
}

static bool droid_idmap_chgrp_ok(struct user_namespace *mnt_userns,
				 const struct inode *inode, vfsgid_t ia_vfsgid)
{
	struct user_namespace *fs_userns = inode->i_sb->s_user_ns;
	kuid_t i_kuid = droid_idmap_kuid_to_mnt(mnt_userns, fs_userns,
						inode->i_uid);
	kgid_t i_kgid = droid_idmap_kgid_to_mnt(mnt_userns, fs_userns,
						inode->i_gid);
	vfsuid_t vfsuid = VFSUIDT_INIT(i_kuid);
	vfsgid_t vfsgid = VFSGIDT_INIT(i_kgid);

	if (vfsuid_eq_kuid(vfsuid, current_fsuid())) {
		if (vfsgid_eq(ia_vfsgid, vfsgid))
			return true;
		if (vfsgid_in_group_p(ia_vfsgid))
			return true;
	}
	if (droid_idmap_capable_wrt_inode(mnt_userns, inode, CAP_CHOWN))
		return true;
	if (!vfsgid_valid(vfsgid) &&
	    ns_capable(inode->i_sb->s_user_ns, CAP_CHOWN))
		return true;
	return false;
}

static int droid_hook_setattr_prepare(struct user_namespace *mnt_userns,
				      struct dentry *dentry,
				      struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	unsigned int ia_valid = attr->ia_valid;
	kgid_t i_kgid;

	if (!droid_idmap_inode_mapped(mnt_userns, inode))
		return real_setattr_prepare(mnt_userns, dentry, attr);

	if (ia_valid & ATTR_SIZE) {
		if (droid_inode_newsize_ok_fn) {
			int error = droid_inode_newsize_ok_call(inode,
								attr->ia_size);

			if (error)
				return error;
		}
	}

	if (ia_valid & ATTR_FORCE)
		goto kill_priv;

	if ((ia_valid & ATTR_UID) &&
	    !droid_idmap_chown_ok(mnt_userns, inode, attr->ia_vfsuid))
		return -EPERM;
	if ((ia_valid & ATTR_GID) &&
	    !droid_idmap_chgrp_ok(mnt_userns, inode, attr->ia_vfsgid))
		return -EPERM;

	i_kgid = droid_idmap_kgid_to_mnt(mnt_userns, inode->i_sb->s_user_ns,
					 inode->i_gid);
	if (ia_valid & ATTR_MODE) {
		vfsgid_t vfsgid;

		if (!droid_idmap_owner_or_capable(mnt_userns, inode))
			return -EPERM;
		if (ia_valid & ATTR_GID)
			vfsgid = attr->ia_vfsgid;
		else
			vfsgid = VFSGIDT_INIT(i_kgid);
		if (!vfsgid_in_group_p(vfsgid) &&
		    !droid_idmap_capable_wrt_inode(mnt_userns, inode,
						   CAP_FSETID))
			attr->ia_mode &= ~S_ISGID;
	}

	if (ia_valid & (ATTR_MTIME_SET | ATTR_ATIME_SET | ATTR_TIMES_SET)) {
		if (!droid_idmap_owner_or_capable(mnt_userns, inode))
			return -EPERM;
	}

kill_priv:
	if (ia_valid & ATTR_KILL_PRIV) {
		int error = 0;

		if (droid_security_inode_killpriv_fn)
			error = droid_security_inode_killpriv_fn(mnt_userns,
								dentry);
		if (error)
			return error;
	}
	return 0;
}

static void droid_hook_setattr_copy(struct user_namespace *mnt_userns,
				    struct inode *inode,
				    const struct iattr *attr)
{
	unsigned int ia_valid = attr->ia_valid;
	struct user_namespace *fs_userns;

	if (!droid_idmap_inode_mapped(mnt_userns, inode)) {
		real_setattr_copy(mnt_userns, inode, attr);
		return;
	}

	fs_userns = inode->i_sb->s_user_ns;
	if (ia_valid & ATTR_UID)
		inode->i_uid = droid_idmap_kuid_to_fs(mnt_userns, fs_userns,
						      vfsuid_into_kuid(attr->ia_vfsuid));
	if (ia_valid & ATTR_GID)
		inode->i_gid = droid_idmap_kgid_to_fs(mnt_userns, fs_userns,
						      vfsgid_into_kgid(attr->ia_vfsgid));
	if (ia_valid & ATTR_ATIME)
		inode->i_atime = attr->ia_atime;
	if (ia_valid & ATTR_MTIME)
		inode->i_mtime = attr->ia_mtime;
	if (ia_valid & ATTR_CTIME)
		inode->i_ctime = attr->ia_ctime;
	if (ia_valid & ATTR_MODE) {
		umode_t mode = attr->ia_mode;
		kgid_t i_kgid = droid_idmap_kgid_to_mnt(mnt_userns, fs_userns,
							inode->i_gid);
		vfsgid_t vfsgid = VFSGIDT_INIT(i_kgid);

		if (!vfsgid_in_group_p(vfsgid) &&
		    !droid_idmap_capable_wrt_inode(mnt_userns, inode,
						   CAP_FSETID))
			mode &= ~S_ISGID;
		inode->i_mode = mode;
	}
}

static inline bool droid_setattr_vfsuid(struct iattr *attr, kuid_t kuid)
{
	uid_t uid;

	if (!uid_valid(kuid))
		return false;
	attr->ia_valid |= ATTR_UID;
	attr->ia_vfsuid = VFSUIDT_INIT(kuid);
	return true;
}

static inline bool droid_setattr_vfsgid(struct iattr *attr, kgid_t kgid)
{
	if (!gid_valid(kgid))
		return false;
	attr->ia_valid |= ATTR_GID;
	attr->ia_vfsgid = VFSGIDT_INIT(kgid);
	return true;
}

static int droid_break_deleg_wait(struct inode **delegated_inode)
{
	struct inode *inode = *delegated_inode;
	int ret = 0;

	if (droid_break_lease_fn && inode->i_flctx &&
	    !list_empty_careful(&inode->i_flctx->flc_lease))
		ret = droid_break_lease_call(inode, O_WRONLY, FL_DELEG);
	iput(inode);
	*delegated_inode = NULL;
	return ret;
}

static int droid_hook_chown_common(const struct path *path, uid_t user,
				   gid_t group)
{
	struct inode *inode = path->dentry->d_inode;
	struct inode *delegated_inode = NULL;
	struct user_namespace *mnt_userns;
	struct user_namespace *fs_userns;
	struct iattr newattrs;
	kuid_t uid;
	kgid_t gid;
	int error;

	if (!droid_idmap_inode_mapped(mnt_user_ns(path->mnt), inode))
		return real_chown_common(path, user, group);

	mnt_userns = mnt_user_ns(path->mnt);
	fs_userns = inode->i_sb->s_user_ns;

	/* user/group are IDs in the caller's user namespace. */
	uid = (user == (uid_t)-1) ? INVALID_UID
				  : vns_make_kuid(current_user_ns(), user);
	gid = (group == (gid_t)-1) ? INVALID_GID
				   : vns_make_kgid(current_user_ns(), group);

retry_deleg:
	newattrs.ia_vfsuid = INVALID_VFSUID;
	newattrs.ia_vfsgid = INVALID_VFSGID;
	newattrs.ia_valid = ATTR_CTIME;
	if ((user != (uid_t)-1) && !droid_setattr_vfsuid(&newattrs, uid))
		return -EINVAL;
	if ((group != (gid_t)-1) && !droid_setattr_vfsgid(&newattrs, gid))
		return -EINVAL;
	if (!S_ISDIR(inode->i_mode))
		newattrs.ia_valid |= ATTR_KILL_SUID | ATTR_KILL_SGID |
				     ATTR_KILL_PRIV;
	inode_lock(inode);
	error = security_path_chown(
		path,
		droid_idmap_kuid_to_fs(mnt_userns, fs_userns,
				       vfsuid_into_kuid(newattrs.ia_vfsuid)),
		droid_idmap_kgid_to_fs(mnt_userns, fs_userns,
				       vfsgid_into_kgid(newattrs.ia_vfsgid)));
	if (!error)
		error = droid_notify_change_fn ?
			droid_notify_change_call(mnt_userns, path->dentry,
						 &newattrs, &delegated_inode) :
			-EOPNOTSUPP;
	inode_unlock(inode);
	if (delegated_inode) {
		error = droid_break_deleg_wait(&delegated_inode);
		if (!error)
			goto retry_deleg;
	}
	return error;
}
#endif /* DROID_IDMAP_VFS_BUILT */

#if DROID_IDMAP_VFS_BUILT && defined(CONFIG_ARM64)
/*
 * Resolve an fd to a struct file, handling O_PATH fds that fget() refuses.
 * Uses the exported fget_raw() when available; falls back to a direct
 * fdtable lookup under RCU on vendor kernels that do not export it.
 */
static struct file *__nocfi droid_fget_raw(unsigned int fd)
{
	struct file *f;
	struct files_struct *files;
	struct fdtable *fdt;

	if (droid_fget_raw_fn)
		return droid_fget_raw_fn(fd);

	files = current->files;
	if (!files)
		return NULL;
	spin_lock(&files->file_lock);
	fdt = files_fdtable(files);
	if (fdt && fd < fdt->max_fds) {
		f = rcu_dereference_protected(fdt->fd[fd],
			lockdep_is_held(&files->file_lock));
		if (f)
			get_file(f);
	} else {
		f = NULL;
	}
	spin_unlock(&files->file_lock);
	return f;
}

static long droid_mount_setattr_idmap(const struct pt_regs *regs)
{
	unsigned long fd = regs->regs[0];
	const char __user *path = (const char __user *)regs->regs[1];
	unsigned int flags = (unsigned int)regs->regs[2];
	const void __user *uattr = (const void __user *)regs->regs[3];
	size_t usize = (size_t)regs->regs[4];
	struct mount_attr attr;
	struct file *file;
	struct file *nsfile = NULL;
	struct ns_common *ns;
	struct user_namespace *mnt_userns;
	struct user_namespace *fs_userns;
	struct droid_mount_head *mh;
	struct vfsmount *mnt;
	struct super_block *sb;
	unsigned int new_flags;
	char first;

	if (usize < sizeof(attr))
		return real_mount_setattr(regs);
	if (copy_from_user(&attr, uattr, sizeof(attr)))
		return -EFAULT;
	if (!(attr.attr_set & MOUNT_ATTR_IDMAP))
		return real_mount_setattr(regs);

	if (usize > PAGE_SIZE)
		return -E2BIG;
	if (!(flags & AT_EMPTY_PATH) || (flags & ~AT_EMPTY_PATH))
		return -EOPNOTSUPP;
	if (path) {
		if (get_user(first, path))
			return -EFAULT;
		if (first != '\0')
			return -EOPNOTSUPP;
	}
	if (attr.attr_clr & MOUNT_ATTR_IDMAP)
		return -EINVAL;
	if ((attr.attr_set | attr.attr_clr) & ~DROID_MOUNT_ATTR_SUPPORTED)
		return -EOPNOTSUPP;
	if (attr.propagation)
		return -EOPNOTSUPP;
	if (attr.userns_fd > INT_MAX)
		return -EINVAL;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (attr.propagation)
		return -EOPNOTSUPP;
	if (attr.userns_fd > INT_MAX)
		return -EINVAL;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	file = droid_fget_raw(fd);
	if (!file)
		return -EBADF;
	if (!(file->f_mode & FMODE_PATH) ||
	    file->f_path.dentry != file->f_path.mnt->mnt_root) {
		fput(file);
		return -EINVAL;
	}

	mnt = file->f_path.mnt;
	mh = container_of(mnt, struct droid_mount_head, mnt);
	if (mh->mnt_parent != (void *)mh ||
	    mh->mnt_mountpoint != mnt->mnt_root) {
		fput(file);
		return -EOPNOTSUPP;
	}

	nsfile = fget((int)attr.userns_fd);
	if (!nsfile) {
		fput(file);
		return -EBADF;
	}
	if (!droid_proc_ns_file_fn || !droid_proc_ns_file_fn(nsfile)) {
		fput(nsfile);
		fput(file);
		return -EINVAL;
	}
	ns = get_proc_ns(file_inode(nsfile));
	if (!ns || !ns->ops || ns->ops->type != CLONE_NEWUSER) {
		fput(nsfile);
		fput(file);
		return -EINVAL;
	}
	mnt_userns = container_of(ns, struct user_namespace, ns);
	if (mnt_userns == vns_real_init_user_ns) {
		fput(nsfile);
		fput(file);
		return -EPERM;
	}
	if (!vns_user_ns_is_vendored(mnt_userns)) {
		fput(nsfile);
		fput(file);
		return -EINVAL;
	}
	if (!ns_capable(mnt_userns, CAP_SYS_ADMIN)) {
		fput(nsfile);
		fput(file);
		return -EPERM;
	}

	sb = mnt->mnt_sb;
	fs_userns = sb->s_user_ns;
	if (mnt_userns == fs_userns ||
	    !(sb->s_type->fs_flags & FS_ALLOW_IDMAP) ||
	    mnt->mnt_userns != vns_real_init_user_ns ||
	    !ns_capable(fs_userns, CAP_SYS_ADMIN)) {
		fput(nsfile);
		fput(file);
		return -EINVAL;
	}

	new_flags = mnt->mnt_flags;
	if (attr.attr_clr & MOUNT_ATTR_RDONLY) {
		if (mnt->mnt_flags & MNT_LOCK_READONLY)
			goto out_eperm;
		new_flags &= ~MNT_READONLY;
	}
	if (attr.attr_clr & MOUNT_ATTR_NOSUID) {
		if (mnt->mnt_flags & MNT_LOCK_NOSUID)
			goto out_eperm;
		new_flags &= ~MNT_NOSUID;
	}
	if (attr.attr_clr & MOUNT_ATTR_NODEV) {
		if (mnt->mnt_flags & MNT_LOCK_NODEV)
			goto out_eperm;
		new_flags &= ~MNT_NODEV;
	}
	if (attr.attr_clr & MOUNT_ATTR_NOEXEC) {
		if (mnt->mnt_flags & MNT_LOCK_NOEXEC)
			goto out_eperm;
		new_flags &= ~MNT_NOEXEC;
	}
	if (attr.attr_set & MOUNT_ATTR_RDONLY)
		new_flags |= MNT_READONLY;
	if (attr.attr_set & MOUNT_ATTR_NOSUID)
		new_flags |= MNT_NOSUID;
	if (attr.attr_set & MOUNT_ATTR_NODEV)
		new_flags |= MNT_NODEV;
	if (attr.attr_set & MOUNT_ATTR_NOEXEC)
		new_flags |= MNT_NOEXEC;

	/* Take the mount's reference before publishing it. */
	mnt_userns = vns_get_user_ns(mnt_userns);
	smp_store_release(&mnt->mnt_userns, mnt_userns);
	WRITE_ONCE(mnt->mnt_flags, new_flags);

	fput(nsfile);
	fput(file);
	return 0;

out_eperm:
	fput(nsfile);
	fput(file);
	return -EPERM;
}
#endif

#if DROID_IDMAP_VFS_BUILT
static const char * const droid_mount_setattr_names[] = {
#if defined(CONFIG_ARM64)
	"__arm64_sys_mount_setattr",
#endif
#if defined(CONFIG_X86_64)
	"__x64_sys_mount_setattr",
#endif
	NULL,
};
static const char * const droid_generic_fillattr_names[] = {
	"generic_fillattr", NULL,
};
static const char * const droid_generic_permission_names[] = {
	"generic_permission", NULL,
};
static const char * const droid_inode_owner_or_capable_names[] = {
	"inode_owner_or_capable", NULL,
};
static const char * const droid_inode_permission_names[] = {
	"inode_permission", NULL,
};
static const char * const droid_inode_init_owner_names[] = {
	"inode_init_owner", NULL,
};
static const char * const droid_setattr_prepare_names[] = {
	"setattr_prepare", NULL,
};
static const char * const droid_setattr_copy_names[] = {
	"setattr_copy", NULL,
};
static const char * const droid_chown_common_names[] = {
	"chown_common", NULL,
};

#if defined(CONFIG_ARM64)
static long droid_hook_mount_setattr(const struct pt_regs *regs)
{
	struct mount_attr attr;

	if (real_mount_setattr &&
	    !copy_from_user(&attr, (const void __user *)regs->regs[3],
			    sizeof(attr)) &&
	    (attr.attr_set & MOUNT_ATTR_IDMAP))
		return droid_mount_setattr_idmap(regs);
	return real_mount_setattr(regs);
}
#endif

static struct shadow_hook droid_idmap_hooks[] = {
	SHADOW_HOOK(droid_generic_fillattr_names,
		    droid_hook_generic_fillattr, &real_generic_fillattr),
	SHADOW_HOOK(droid_generic_permission_names,
		    droid_hook_generic_permission, &real_generic_permission),
	SHADOW_HOOK(droid_inode_owner_or_capable_names,
		    droid_hook_inode_owner_or_capable,
		    &real_inode_owner_or_capable),
	SHADOW_HOOK(droid_inode_permission_names,
		    droid_hook_inode_permission, &real_inode_permission),
	SHADOW_HOOK(droid_inode_init_owner_names,
		    droid_hook_inode_init_owner, &real_inode_init_owner),
	SHADOW_HOOK(droid_setattr_prepare_names,
		    droid_hook_setattr_prepare, &real_setattr_prepare),
	SHADOW_HOOK(droid_setattr_copy_names,
		    droid_hook_setattr_copy, &real_setattr_copy),
	SHADOW_HOOK(droid_chown_common_names,
		    droid_hook_chown_common, &real_chown_common),
#if defined(CONFIG_ARM64)
	SHADOW_HOOK(droid_mount_setattr_names,
		    droid_hook_mount_setattr, &real_mount_setattr),
#endif
};

int vns_idmap_vfs_init(void)
{
	int i, installed = 0;

	if (droid_idmap_vfs_attempted)
		return 0;
	droid_idmap_vfs_attempted = true;

	if (vns_native_userns_core_available()) {
		LKM4CTR_INFO(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: native userns core present, skipping shim");
		return 0;
	}

	droid_proc_ns_file_fn =
		(bool (*)(const struct file *))shadow_hook_resolve("proc_ns_file");
	if (!droid_proc_ns_file_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: proc_ns_file not resolved");
	droid_fget_raw_fn =
		(struct file *(*)(unsigned int))shadow_hook_resolve("fget_raw");
	/* fget_raw() is resolved at runtime when available; the idmap path
	 * falls back to a direct fdtable lookup on kernels that do not
	 * export it, so a missing symbol no longer disables the shim. */
	if (!droid_fget_raw_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: fget_raw not resolved; using fdtable fallback");
	droid_security_inode_killpriv_fn =
		(int (*)(struct user_namespace *, struct dentry *))
		shadow_hook_resolve("security_inode_killpriv");
	if (!droid_security_inode_killpriv_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: security_inode_killpriv not exported; owner-mapped setattr skips it");
	droid_security_inode_permission_fn =
		(int (*)(struct inode *, int))
		shadow_hook_resolve("security_inode_permission");
	if (!droid_security_inode_permission_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: security_inode_permission not exported; owner-mapped permission skips it");
	droid_inode_newsize_ok_fn =
		(int (*)(const struct inode *, loff_t))
		shadow_hook_resolve("inode_newsize_ok");
	if (!droid_inode_newsize_ok_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: inode_newsize_ok not resolved");
	droid_notify_change_fn =
		(int (*)(struct user_namespace *, struct dentry *,
			 struct iattr *, struct inode **))
		shadow_hook_resolve("notify_change");
	if (!droid_notify_change_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: notify_change not resolved");
	droid_break_lease_fn =
		(int (*)(struct inode *, unsigned int, unsigned int))
		shadow_hook_resolve("__break_lease");
	if (!droid_break_lease_fn)
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: __break_lease not resolved; chown skips delegation wait");

	for (i = 0; i < ARRAY_SIZE(droid_idmap_hooks); i++) {
		int ret = shadow_hook_install(&droid_idmap_hooks[i]);

		if (ret == 0)
			installed++;
		else
			LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
				     "idmap vfs: hook %d (%s) failed: %d",
				     i, droid_idmap_hooks[i].resolved_name,
				     ret);
	}

	if (!real_mount_setattr || !real_generic_fillattr ||
	    !real_generic_permission || !real_inode_owner_or_capable ||
	    !real_inode_permission ||
	    !real_inode_init_owner || !real_setattr_prepare ||
	    !real_setattr_copy || !real_chown_common ||
	    !droid_inode_newsize_ok_fn || !droid_notify_change_fn) {
		LKM4CTR_WARN(DROID_IDMAP_VFS_TAG,
			     "idmap vfs: incomplete hook set (%d installed), disabling",
			     installed);
		for (i = 0; i < ARRAY_SIZE(droid_idmap_hooks); i++) {
			if (droid_idmap_hooks[i].installed)
				shadow_hook_remove(&droid_idmap_hooks[i]);
		}
		return -ENOENT;
	}

	droid_idmap_vfs_ready = true;
	LKM4CTR_INFO(DROID_IDMAP_VFS_TAG,
		     "idmap vfs shim active: %d hook(s), proc_ns_file=%s",
		     installed, droid_proc_ns_file_fn ? "yes" : "no");
	return 0;
}

void vns_idmap_vfs_exit(void)
{
	int i;

	if (!droid_idmap_vfs_ready)
		return;
	for (i = ARRAY_SIZE(droid_idmap_hooks) - 1; i >= 0; i--) {
		if (droid_idmap_hooks[i].installed)
			shadow_hook_remove(&droid_idmap_hooks[i]);
	}
	droid_idmap_vfs_ready = false;
	droid_proc_ns_file_fn = NULL;
	droid_fget_raw_fn = NULL;
	droid_security_inode_killpriv_fn = NULL;
	droid_security_inode_permission_fn = NULL;
	droid_inode_newsize_ok_fn = NULL;
	droid_notify_change_fn = NULL;
	droid_break_lease_fn = NULL;
	LKM4CTR_INFO(DROID_IDMAP_VFS_TAG, "idmap vfs shim removed");
}

size_t vns_idmap_vfs_diag_snprintf(char *buf, size_t buflen)
{
	return scnprintf(buf, buflen,
			 "vfs_shim: %s\nvfs_hooks: translated fillattr/permission/owner/init_owner/setattr/mount_setattr\n",
			 droid_idmap_vfs_ready ? "active" : "inactive");
}
#else
int vns_idmap_vfs_init(void)
{
	return 0;
}

void vns_idmap_vfs_exit(void)
{
}

size_t vns_idmap_vfs_diag_snprintf(char *buf, size_t buflen)
{
	return scnprintf(buf, buflen,
			 "vfs_shim: unsupported on this kernel version\n");
}
#endif
