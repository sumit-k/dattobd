// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (C) 2022 Datto Inc.
 */

#include "module_control.h"

#include "dattobd.h"
#include "includes.h"
#include "callback_refs.h"
#include "ioctl_handlers.h"
#include "logging.h"
#include "proc_seq_file.h"
#include "snap_device.h"
#include "tracer.h"
#include "tracer_helper.h"
#include "ftrace_hooking.h"

// current lowest supported kernel = 2.6.18
#include <linux/vmalloc.h>
#include <linux/cdev.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/mm.h>

// basic information
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Tom Caputi");
MODULE_DESCRIPTION("Kernel module for supporting block device snapshots and "
                   "incremental backups.");
MODULE_VERSION(DATTOBD_VERSION);
MODULE_SOFTDEP("pre: libcrc32c");

#define DATTOBD_DEFAULT_SNAP_DEVICES 24
#define DATTOBD_MAX_SNAP_DEVICES 255
#define LOG_BUFFER_SIZE (16 * 1024 * 1024)
#define METADATA_AREA_SIZE 64

//Match with userspace control program
#define IOCTL_MAGIC 'k'
#define IOCTL_SETUP_BUFFER _IO(IOCTL_MAGIC, 1)
#define IOCTL_TEARDOWN_BUFFER _IO(IOCTL_MAGIC, 2)

unsigned int highest_minor;
unsigned int lowest_minor;
int major;

#define LOGGING_PREFIX "dattobd-logger"
#define CTL_DEVICE_NAME "dattobd_log_ctl"
#define CLASS_NAME "dattobd_log_class"



/*
 * Global module parameters
 */
int dattobd_may_hook_syscalls = 1;
unsigned long dattobd_cow_max_memory_default = (300 * 1024 * 1024);
unsigned int dattobd_cow_fallocate_percentage_default = 10;
unsigned int dattobd_max_snap_devices = DATTOBD_DEFAULT_SNAP_DEVICES;
int dattobd_debug = 0;

module_param_named(may_hook_syscalls, dattobd_may_hook_syscalls, int, S_IRUGO);
MODULE_PARM_DESC(may_hook_syscalls,
                 "if true, allows the kernel module to find and alter the "
                 "system call table to allow tracing to work across remounts");

module_param_named(cow_max_memory_default, dattobd_cow_max_memory_default,
                   ulong, 0);
MODULE_PARM_DESC(cow_max_memory_default,
                 "default maximum cache size (in bytes)");

module_param_named(cow_fallocate_percentage_default,
                   dattobd_cow_fallocate_percentage_default, uint, 0);
MODULE_PARM_DESC(
        cow_fallocate_percentage_default,
        "default space allocated to the cow file (as integer percentage)");

module_param_named(max_snap_devices, dattobd_max_snap_devices, uint, S_IRUGO);
MODULE_PARM_DESC(max_snap_devices, "maximum number of tracers available");

module_param_named(debug, dattobd_debug, int, S_IRUGO | S_IWUSR);
MODULE_PARM_DESC(debug, "enables debug logging");

char *log_buffer;
u64 commit_offset;
atomic64_t io_seq_counter;
DEFINE_SPINLOCK(buffer_lock);
static dev_t ctl_dev_num;
static struct cdev ctl_cdev;
static struct class *my_class;
static DEFINE_MUTEX(setup_mutex);

unsigned int highest_minor;
unsigned int lowest_minor;
int major;
static struct proc_dir_entry *info_proc;

static const struct file_operations snap_control_fops = {
        .owner = THIS_MODULE,
        .unlocked_ioctl = ctrl_ioctl,
        .compat_ioctl = ctrl_ioctl,
        .open = nonseekable_open,
        .llseek = noop_llseek,
};

static struct miscdevice snap_control_device = {
        .minor = MISC_DYNAMIC_MINOR,
        .name = CONTROL_DEVICE_NAME,
        .fops = &snap_control_fops,
};

static int ctl_open(struct inode *inode, struct file *filp);
static int ctl_release(struct inode *inode, struct file *filp);
static int my_mmap(struct file *filp, struct vm_area_struct *vma);
static long ctl_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
static vm_fault_t ctl_fault(struct vm_fault *vmf);

static const struct vm_operations_struct ctl_vm_ops = { .fault = ctl_fault, };
static const struct file_operations ctl_fops = {
	.owner = THIS_MODULE,
	.open = ctl_open,
	.release = ctl_release,
	.unlocked_ioctl = ctl_ioctl,
	.mmap = my_mmap,
};

static void unregister_logger_control_interface(void)
{
	pr_info(LOGGING_PREFIX ": cleaning up control plane.\n");
	if (!IS_ERR_OR_NULL(my_class)) {
		cdev_del(&ctl_cdev);
		device_destroy(my_class, ctl_dev_num);
		class_destroy(my_class);
	}
	if (ctl_dev_num) {
		unregister_chrdev_region(ctl_dev_num, 1);
	}
	if (log_buffer) {
		vfree(log_buffer);
		log_buffer = NULL;
	}
}





#ifndef HAVE_PROC_CREATE
//#if LINUX_VERSION_CODE < KERNEL_VERSION(2,6,25)

/**
 * proc_create() - Creates the datto info file in /proc.
 * @name: The name of the /proc file.
 * @mode: The mode of the /proc file.
 * @parent: The parent directory, NULL for default.
 * @proc_fops: The file ops structure.
 *
 * Return:
 * The proc dir entry.
 */
static struct proc_dir_entry *
proc_create(const char *name, mode_t mode, struct proc_dir_entry *parent,
            const struct file_operations *proc_fops)
{
        struct proc_dir_entry *ent;

        ent = create_proc_entry(name, mode, parent);
        if (!ent)
                goto error;

        ent->proc_fops = proc_fops;

        return ent;

error:
        return NULL;
}
#endif

/**
 * unregister_ioctl_control_interface() - Tears down the miscellaneous device
 * driver created to provide user space with an IOCTL API to control this block
 * device driver.
 */
static void unregister_ioctl_control_interface(void)
{
        LOG_DEBUG("unregistering control device");
        misc_deregister(&snap_control_device);
}

/**
 * unregister_sequential_file_in_proc - Tears down the sequential file in /proc.
 */
static void unregister_sequential_file_in_proc(void)
{
        LOG_DEBUG("unregistering /proc file");
        remove_proc_entry(INFO_PROC_FILE, NULL);
}

/**
 * unregister_blkdev_from_kernel() - The dattobd device driver will be
 * unregistered with the kernel
 */
static void unregister_blkdev_from_kernel(void)
{
        LOG_DEBUG("unregistering device driver from the kernel");
        unregister_blkdev(major, DRIVER_NAME);
}

/**
 * agent_exit() - The function used to destroy the dattobd module.
 */
static void agent_exit(void)
{
        LOG_DEBUG("module exit");

        unregister_logger_control_interface();
        //restore_system_call_table();

        unregister_ftrace_hooks();

        unregister_ioctl_control_interface();

        unregister_sequential_file_in_proc();

        cleanup_snap_device_array();

        unregister_blkdev_from_kernel();
}

module_exit(agent_exit);

/**
 * calc_max_snap_devices_and_init_minor_range() - Determines the maximum allowed
 * snap devices and initializes the minor range.
 */
static void calc_max_snap_devices_and_init_minor_range(void)
{
        // init minor range
        if (dattobd_max_snap_devices == 0 ||
            dattobd_max_snap_devices > DATTOBD_MAX_SNAP_DEVICES) {
                const unsigned int nr_devices =
                        dattobd_max_snap_devices == 0 ?
                                DATTOBD_DEFAULT_SNAP_DEVICES :
                                DATTOBD_MAX_SNAP_DEVICES;
                LOG_WARN(
                        "invalid number of snapshot devices (%u), setting to %u",
                        dattobd_max_snap_devices, nr_devices);
                dattobd_max_snap_devices = nr_devices;
        }

        highest_minor = 0;
        lowest_minor = dattobd_max_snap_devices - 1;
}

static int register_logger_control_interface(void)
{
	int result = 0;
	pr_info(LOGGING_PREFIX ": initializing control plane.\n");

	result = alloc_chrdev_region(&ctl_dev_num, 0, 1, CTL_DEVICE_NAME);
	if (result < 0) {
		pr_err(LOGGING_PREFIX ": alloc_chrdev_region failed\n");
		return result;
	}

	my_class = class_create(CLASS_NAME);
	if (IS_ERR(my_class)) {
		result = PTR_ERR(my_class);
		unregister_chrdev_region(ctl_dev_num, 1);
		ctl_dev_num = 0;
		return result;
	}

	if (device_create(my_class, NULL, ctl_dev_num, NULL, CTL_DEVICE_NAME) == NULL) {
		result = -EINVAL;
		class_destroy(my_class);
		my_class = NULL;
		unregister_chrdev_region(ctl_dev_num, 1);
		ctl_dev_num = 0;
		return result;
	}

	cdev_init(&ctl_cdev, &ctl_fops);
	result = cdev_add(&ctl_cdev, ctl_dev_num, 1);
	if (result < 0) {
		pr_err(LOGGING_PREFIX ": cdev_add failed\n");
		device_destroy(my_class, ctl_dev_num);
		class_destroy(my_class);
		my_class = NULL;
		unregister_chrdev_region(ctl_dev_num, 1);
		ctl_dev_num = 0;
		return result;
	}

	return 0; // Success
}

/**
 * register_blkdev_and_get_major_number() - The dattobd device driver will be
 * registered with the kernel and ready for business after this call.
 *
 * Return:
 * * 0 - success
 * * !0 - Not successful, the value gives some indication of what went wrong.
 */
static int register_blkdev_and_get_major_number(void)
{
        // dynamically get a major number for the driver
        LOG_DEBUG("get major number");
        major = register_blkdev(0, DRIVER_NAME);
        if (major <= 0) {
                return -EBUSY;
        }

        return 0;
}

/**
 * register_sequential_file_in_proc - Sets up the sequential file in /proc.
 * The sequential file is used to provide access to information about snap
 * devices managed by this driver.
 *
 * Return:
 * * 0 - success
 * * !0 - Not successful, the value gives some indication of what went wrong.
 */
static int register_sequential_file_in_proc(void)
{
        LOG_DEBUG("registering proc file");
        info_proc = proc_create(INFO_PROC_FILE, 0, NULL, get_proc_fops());
        if (!info_proc) {
                return -ENOENT;
        }

        return 0;
}

/**
 * register_ioctl_control_interface() - Creates a miscellaneous device driver
 *                                      that provides an IOCTL control API for
 *                                      this block device driver. After this
 *                                      call there will be a device file
 *                                      created in /dev that can be used to
 *                                      issue IOCTL commands to, for instance,
 *                                      create or remove snapshots.
 *
 * Return:
 * * 0 - success
 * * !0 - Not successful, the value gives some indication of what went wrong.
 */
static int register_ioctl_control_interface(void)
{
        LOG_DEBUG("registering control device");
        return misc_register(&snap_control_device);
}

/**
 * agent_init() - The function to setup the dattobd module.
 *
 * Return:
 * * 0  - The module was successfully initialized.
 * * !0 - Not successful, the value gives some indication of what went wrong.
 */
static int __init agent_init(void)
{
        int ret;

        LOG_DEBUG("module init");

        mutex_init(&ioctl_mutex);

#ifndef USE_BDOPS_SUBMIT_BIO
        // mrf ref hashtable init
        mrf_tracking_init();
#endif

        ret = register_logger_control_interface();
        if (ret) {
                LOG_ERROR(ret, "error registering logger control device");
                goto error; // The agent_exit will handle partial cleanup
        }

        calc_max_snap_devices_and_init_minor_range();

        ret = register_blkdev_and_get_major_number();
        if (ret) {
                LOG_ERROR(ret, "error requesting major number from the kernel");
                goto error;
        }

        ret = init_snap_device_array();
        if (ret) {
                LOG_ERROR(ret, "error initializing global device array");
                goto error;
        }

        ret = register_sequential_file_in_proc();
        if (ret) {
                LOG_ERROR(ret, "error registering proc file");
                goto error;
        }

        ret = register_ioctl_control_interface();
        if (ret) {
                LOG_ERROR(ret, "error registering control device");
                goto error;
        }

        ret = register_ftrace_hooks();
        if (ret) {
                LOG_ERROR(ret, "error installing ftrace mount hook");
                goto error;
        }
        
        return 0;

error:
        agent_exit();
        return ret;
}
module_init(agent_init);


static int ctl_open(struct inode *inode, struct file *filp) {
	if (!try_module_get(THIS_MODULE)) return -ENODEV;
	return 0;
}

static int ctl_release(struct inode *inode, struct file *filp) {
	module_put(THIS_MODULE);
	return 0;
}

static long ctl_ioctl(struct file *filp, unsigned int cmd, unsigned long arg) {
	int ret = 0;
	mutex_lock(&setup_mutex);
	switch (cmd) {
	case IOCTL_SETUP_BUFFER:
		if (log_buffer) { ret = -EEXIST; goto out; }
		log_buffer = vmalloc(LOG_BUFFER_SIZE);
		if (!log_buffer) { ret = -ENOMEM; goto out; }
		commit_offset = METADATA_AREA_SIZE;
		*(u64 *)log_buffer = commit_offset;
		atomic64_set(&io_seq_counter, 0);
		pr_info(LOGGING_PREFIX ": shared buffer created via ioctl.\n");
		break;
	case IOCTL_TEARDOWN_BUFFER:
		if (!log_buffer) { ret = -ENOENT; goto out; }
		vfree(log_buffer);
		log_buffer = NULL;
		pr_info(LOGGING_PREFIX ": shared buffer destroyed via ioctl.\n");
		break;
	default: ret = -EINVAL;
	}
out:
	mutex_unlock(&setup_mutex);
	return ret;
}

static vm_fault_t ctl_fault(struct vm_fault *vmf) {
	struct page *page;
	unsigned long offset = vmf->pgoff << PAGE_SHIFT;
	if (offset >= LOG_BUFFER_SIZE) return VM_FAULT_SIGBUS;
	page = vmalloc_to_page(log_buffer + offset);
	if (!page) return VM_FAULT_SIGBUS;
	get_page(page);
	vmf->page = page;
	return 0;
}

static int my_mmap(struct file *filp, struct vm_area_struct *vma) {
	if (!log_buffer) return -ENODEV;
	vma->vm_ops = &ctl_vm_ops;
	vm_flags_set(vma, VM_IO | VM_MIXEDMAP);
	return 0;
}


