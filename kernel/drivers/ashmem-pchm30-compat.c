// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal shmem-backed /dev/ashmem compatibility misc driver for Linux 6.12 GKI
 * on OPPO A11x (PCHM30) running ColorOS 17 / Android 17.
 *
 * Fixes isolated WebView / Chromium sandbox processes (com.google.android.webview)
 * spinning at 200% CPU with:
 *   E ashmem : readlink(/proc/self/fd/N) failed: Operation not permitted
 *   E ashmem : Unable to stat ashmem device: No such file or directory
 *
 * Strictly backed by standard kernel shmem_file_setup() with full ashmem ioctl
 * compatibility (64-bit & compat 32-bit).
 */

#include <linux/compat.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define ASHMEM_NAME_LEN			256
#define ASHMEM_NAME_PREFIX		"dev/ashmem/"
#define ASHMEM_NAME_PREFIX_LEN		(sizeof(ASHMEM_NAME_PREFIX) - 1)
#define ASHMEM_FULL_NAME_LEN		(ASHMEM_NAME_LEN + ASHMEM_NAME_PREFIX_LEN)

#define ASHMEM_NOT_PURGED		0
#define ASHMEM_IS_PINNED		1
#define ASHMEM_PROT_MASK		(PROT_EXEC | PROT_READ | PROT_WRITE)

struct ashmem_pin {
	__u32 offset;
	__u32 len;
};

#define __ASHMEMIOC			0x77
#define ASHMEM_SET_NAME			_IOW(__ASHMEMIOC, 1, char[ASHMEM_NAME_LEN])
#define ASHMEM_GET_NAME			_IOR(__ASHMEMIOC, 2, char[ASHMEM_NAME_LEN])
#define ASHMEM_SET_SIZE			_IOW(__ASHMEMIOC, 3, size_t)
#define ASHMEM_GET_SIZE			_IO(__ASHMEMIOC, 4)
#define ASHMEM_SET_PROT_MASK		_IOW(__ASHMEMIOC, 5, unsigned long)
#define ASHMEM_GET_PROT_MASK		_IO(__ASHMEMIOC, 6)
#define ASHMEM_PIN			_IOW(__ASHMEMIOC, 7, struct ashmem_pin)
#define ASHMEM_UNPIN			_IOW(__ASHMEMIOC, 8, struct ashmem_pin)
#define ASHMEM_GET_PIN_STATUS		_IO(__ASHMEMIOC, 9)
#define ASHMEM_PURGE_ALL_CACHES		_IO(__ASHMEMIOC, 10)

#ifdef CONFIG_COMPAT
#define COMPAT_ASHMEM_SET_SIZE		_IOW(__ASHMEMIOC, 3, compat_size_t)
#define COMPAT_ASHMEM_SET_PROT_MASK	_IOW(__ASHMEMIOC, 5, compat_ulong_t)
#endif

struct pchm30_ashmem_area {
	struct mutex lock;
	char name[ASHMEM_FULL_NAME_LEN];
	struct file *file;
	size_t size;
	unsigned long prot_mask;
};

static int pchm30_ashmem_open(struct inode *inode, struct file *file)
{
	struct pchm30_ashmem_area *asma;

	asma = kzalloc(sizeof(*asma), GFP_KERNEL);
	if (!asma)
		return -ENOMEM;

	mutex_init(&asma->lock);
	memcpy(asma->name, ASHMEM_NAME_PREFIX, ASHMEM_NAME_PREFIX_LEN);
	asma->prot_mask = ASHMEM_PROT_MASK;
	file->private_data = asma;
	return 0;
}

static int pchm30_ashmem_release(struct inode *inode, struct file *file)
{
	struct pchm30_ashmem_area *asma = file->private_data;

	if (asma) {
		if (asma->file)
			fput(asma->file);
		kfree(asma);
	}
	return 0;
}

static ssize_t pchm30_ashmem_read(struct file *file, char __user *buf,
				  size_t count, loff_t *pos)
{
	struct pchm30_ashmem_area *asma = file->private_data;
	struct file *vmfile;
	ssize_t ret;

	mutex_lock(&asma->lock);
	vmfile = asma->file ? get_file(asma->file) : NULL;
	mutex_unlock(&asma->lock);

	if (!vmfile)
		return 0;

	ret = vfs_read(vmfile, buf, count, pos);
	fput(vmfile);
	return ret;
}

static loff_t pchm30_ashmem_llseek(struct file *file, loff_t offset, int origin)
{
	struct pchm30_ashmem_area *asma = file->private_data;
	struct file *vmfile;
	loff_t ret;

	mutex_lock(&asma->lock);
	if (asma->size == 0) {
		mutex_unlock(&asma->lock);
		return -EINVAL;
	}
	vmfile = asma->file ? get_file(asma->file) : NULL;
	mutex_unlock(&asma->lock);

	if (!vmfile)
		return -EINVAL;

	ret = vfs_llseek(vmfile, offset, origin);
	if (ret >= 0)
		file->f_pos = ret;
	fput(vmfile);
	return ret;
}

static inline vm_flags_t calc_vm_may_flags(unsigned long prot)
{
	return _calc_vm_trans(prot, PROT_READ, VM_MAYREAD) |
	       _calc_vm_trans(prot, PROT_WRITE, VM_MAYWRITE) |
	       _calc_vm_trans(prot, PROT_EXEC, VM_MAYEXEC);
}

static int pchm30_ashmem_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct pchm30_ashmem_area *asma = file->private_data;
	vm_flags_t allowed_may;
	int ret = 0;

	mutex_lock(&asma->lock);

	if (!asma->size) {
		ret = -EINVAL;
		goto out;
	}

	/* Verify requested mapping protections are permitted by prot_mask */
	if ((vma->vm_flags & ~calc_vm_prot_bits(asma->prot_mask, 0)) &
	    calc_vm_prot_bits(ASHMEM_PROT_MASK, 0)) {
		ret = -EPERM;
		goto out;
	}

	allowed_may = calc_vm_may_flags(asma->prot_mask);
	if (!(allowed_may & VM_MAYREAD))
		vm_flags_clear(vma, VM_MAYREAD);
	if (!(allowed_may & VM_MAYWRITE))
		vm_flags_clear(vma, VM_MAYWRITE);
	if (!(allowed_may & VM_MAYEXEC))
		vm_flags_clear(vma, VM_MAYEXEC);

	if (!asma->file) {
		const char *name = asma->name[ASHMEM_NAME_PREFIX_LEN] ?
				   asma->name : "dev/ashmem";
		struct file *vmfile = shmem_file_setup(name, asma->size, 0);

		if (IS_ERR(vmfile)) {
			ret = PTR_ERR(vmfile);
			goto out;
		}
		vmfile->f_mode |= FMODE_LSEEK;
		asma->file = vmfile;
	}

	vma_set_file(vma, asma->file);
	ret = call_mmap(asma->file, vma);
out:
	mutex_unlock(&asma->lock);
	return ret;
}

static long pchm30_ashmem_ioctl_common(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pchm30_ashmem_area *asma = file->private_data;
	long ret = -ENOTTY;

	switch (cmd) {
	case ASHMEM_SET_NAME: {
		char local_name[ASHMEM_NAME_LEN];

		if (strncpy_from_user(local_name, (const char __user *)arg, ASHMEM_NAME_LEN) < 0)
			return -EFAULT;
		local_name[ASHMEM_NAME_LEN - 1] = '\0';

		mutex_lock(&asma->lock);
		if (asma->file) {
			ret = -EINVAL;
		} else {
			strscpy(asma->name + ASHMEM_NAME_PREFIX_LEN, local_name, ASHMEM_NAME_LEN);
			ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	}
	case ASHMEM_GET_NAME:
		mutex_lock(&asma->lock);
		if (asma->name[ASHMEM_NAME_PREFIX_LEN] != '\0') {
			size_t len = strlen(asma->name + ASHMEM_NAME_PREFIX_LEN) + 1;

			if (copy_to_user((void __user *)arg, asma->name + ASHMEM_NAME_PREFIX_LEN, len))
				ret = -EFAULT;
			else
				ret = 0;
		} else {
			if (copy_to_user((void __user *)arg, "dev/ashmem", sizeof("dev/ashmem")))
				ret = -EFAULT;
			else
				ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_SET_SIZE:
		mutex_lock(&asma->lock);
		if (asma->file) {
			ret = -EINVAL;
		} else {
			asma->size = (size_t)arg;
			ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_GET_SIZE:
		ret = (long)asma->size;
		break;
	case ASHMEM_SET_PROT_MASK:
		mutex_lock(&asma->lock);
		if ((asma->prot_mask & arg) != arg) {
			ret = -EINVAL;
		} else {
			asma->prot_mask = arg;
			ret = 0;
		}
		mutex_unlock(&asma->lock);
		break;
	case ASHMEM_GET_PROT_MASK:
		ret = (long)asma->prot_mask;
		break;
	case ASHMEM_PIN:
	case ASHMEM_UNPIN:
		ret = ASHMEM_NOT_PURGED;
		break;
	case ASHMEM_GET_PIN_STATUS:
		ret = ASHMEM_IS_PINNED;
		break;
	case ASHMEM_PURGE_ALL_CACHES:
		ret = 0;
		break;
	default:
		break;
	}
	return ret;
}

#ifdef CONFIG_COMPAT
static long pchm30_ashmem_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case COMPAT_ASHMEM_SET_SIZE:
		cmd = ASHMEM_SET_SIZE;
		break;
	case COMPAT_ASHMEM_SET_PROT_MASK:
		cmd = ASHMEM_SET_PROT_MASK;
		break;
	default:
		break;
	}
	return pchm30_ashmem_ioctl_common(file, cmd, arg);
}
#endif

static const struct file_operations pchm30_ashmem_fops = {
	.owner		= THIS_MODULE,
	.open		= pchm30_ashmem_open,
	.release	= pchm30_ashmem_release,
	.read		= pchm30_ashmem_read,
	.llseek		= pchm30_ashmem_llseek,
	.mmap		= pchm30_ashmem_mmap,
	.unlocked_ioctl	= pchm30_ashmem_ioctl_common,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= pchm30_ashmem_compat_ioctl,
#endif
};

static struct miscdevice pchm30_ashmem_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ashmem",
	.fops	= &pchm30_ashmem_fops,
	.mode	= 0666,
};

static int __init pchm30_ashmem_init(void)
{
	int ret = misc_register(&pchm30_ashmem_misc);

	if (ret)
		pr_err("pchm30_ashmem: failed to register /dev/ashmem: %d\n", ret);
	else
		pr_info("pchm30_ashmem: registered shmem-backed /dev/ashmem compat device\n");
	return ret;
}
device_initcall(pchm30_ashmem_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PCHM30 shmem-backed /dev/ashmem compat driver for Android 17 WebView");
