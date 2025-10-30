#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/timekeeping.h>
#include <linux/crc32c.h>
#include <linux/mm.h>
#include "logger_engine.h"

#define LOGGING_PREFIX "dattobd-logger"
#define CTL_DEVICE_NAME "dattobd_log_ctl"
#define CLASS_NAME "dattobd_log_class"

extern char *log_buffer;
extern u64 commit_offset;
extern atomic64_t io_seq_counter;
extern spinlock_t buffer_lock;
static dev_t ctl_dev_num;
static struct cdev ctl_cdev;
static struct class *my_class;
static DEFINE_MUTEX(setup_mutex);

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

void logger_log_write(struct bio *bio)
{
	struct log_entry_header header;
	struct bvec_iter iter;
	struct bio_vec bvec;
	unsigned int total_len = 0;
	u64 current_pos;

	if (!log_buffer) return;

	bio_for_each_segment(bvec, bio, iter) { total_len += bvec.bv_len; }
	printk(KERN_CRIT ": Write IO detected at offset (sector): %llu length: %u\n",
               	(unsigned long long)bio->bi_iter.bi_sector, total_len);

	if (total_len > 0) {
		spin_lock(&buffer_lock);

		if (commit_offset + sizeof(header) + total_len > LOG_BUFFER_SIZE) {
			commit_offset = METADATA_AREA_SIZE;
		}
		current_pos = commit_offset;
		commit_offset += sizeof(header) + total_len;

		ktime_get_real_ts64((struct timespec64 *)&header.timestamp_ns);
		header.seq_no = atomic64_inc_return(&io_seq_counter);
		header.block_offset = bio->bi_iter.bi_sector;
		header.data_len = total_len;
		header.data_checksum = 0;

		u32 running_checksum = ~0;
		char *current_data_ptr = log_buffer + current_pos + sizeof(header);
		bio_for_each_segment(bvec, bio, iter) {
			char *bio_data_ptr = kmap_atomic(bvec.bv_page);
			unsigned int len = bvec.bv_len;
			memcpy(current_data_ptr, bio_data_ptr + bvec.bv_offset, len);
			running_checksum = crc32c(running_checksum, current_data_ptr, len);
			kunmap_atomic(bio_data_ptr);
			current_data_ptr += len;
	    		printk(KERN_CRIT ": Write IO cksum: %u len: %u\n", running_checksum, len);
		}
		header.data_checksum = ~running_checksum;

		memcpy(log_buffer + current_pos, &header, sizeof(header));
		smp_wmb();
		*(u64 *)log_buffer = commit_offset;

		spin_unlock(&buffer_lock);
	}
    printk(KERN_CRIT "My Kernel Module: This is a debug message 6.\n");
}

int logger_init(void)
{
	int result = 0;
	pr_info(LOGGING_PREFIX ": initializing control plane.\n");

	result = alloc_chrdev_region(&ctl_dev_num, 0, 1, CTL_DEVICE_NAME);
	if (result < 0) { pr_err(LOGGING_PREFIX ": alloc_chrdev_region failed\n"); return result; }

	my_class = class_create(CLASS_NAME);
	if (IS_ERR(my_class)) {
		result = PTR_ERR(my_class);
		goto unreg_chrdev;
	}

	if (device_create(my_class, NULL, ctl_dev_num, NULL, CTL_DEVICE_NAME) == NULL) {
		result = -EINVAL;
		goto destroy_class;
	}

	cdev_init(&ctl_cdev, &ctl_fops);
	result = cdev_add(&ctl_cdev, ctl_dev_num, 1);
	if (result < 0) {
		pr_err(LOGGING_PREFIX ": cdev_add failed\n");
		goto destroy_device;
	}

	return 0;

destroy_device:
	device_destroy(my_class, ctl_dev_num);
destroy_class:
	class_destroy(my_class);
unreg_chrdev:
	unregister_chrdev_region(ctl_dev_num, 1);
	return result;
}

void logger_exit(void)
{
	pr_info(LOGGING_PREFIX ": cleaning up control plane.\n");
	cdev_del(&ctl_cdev);
	device_destroy(my_class, ctl_dev_num);
	class_destroy(my_class);
	unregister_chrdev_region(ctl_dev_num, 1);

	if (log_buffer) {
		vfree(log_buffer);
		log_buffer = NULL;
	}
}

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
        	if (log_buffer) {
           		pr_crit(LOGGING_PREFIX ": Buffer already set up.\n");
            		ret = -EEXIST;
            		goto out;
		}
		log_buffer = vmalloc(LOG_BUFFER_SIZE);
		if (!log_buffer) { 
        		pr_crit(LOGGING_PREFIX ": Setting up log buffer via ioctl failed, vmalloc error.\n");
			ret = -ENOMEM; 
			goto out; 
		}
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
    	pr_crit(LOGGING_PREFIX ": ctl_fault dmsg 1 .\n");
	if (offset >= LOG_BUFFER_SIZE) {
    		pr_crit(LOGGING_PREFIX ": error ctl_fault dmsg 2 .\n");
		return VM_FAULT_SIGBUS;
	}
    	pr_crit(LOGGING_PREFIX ": ctl_fault dmsg 3 .\n");
	page = vmalloc_to_page(log_buffer + offset);
	if (!page) { 
    		pr_crit(LOGGING_PREFIX ": error ctl_fault dmsg 4 .\n");
		return VM_FAULT_SIGBUS;
	}

	get_page(page);
	vmf->page = page;
    	pr_crit(LOGGING_PREFIX ": error ctl_fault dmsg 5 .\n");
	return 0;
}

#if 0
static int my_mmap(struct file *filp, struct vm_area_struct *vma) {
	if (!log_buffer) return -ENODEV;
	vma->vm_ops = &ctl_vm_ops;
	vm_flags_set(vma, VM_IO | VM_MIXEDMAP);
	return 0;
}
#endif

static int my_mmap(struct file *filp, struct vm_area_struct *vma)
{
    unsigned long size = vma->vm_end - vma->vm_start;
    //unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;  // User-provided offset in bytes

    if (!log_buffer) {
        pr_err(LOGGING_PREFIX ": mmap failed, log buffer is not allocated.\n");
        return -ENODEV;
    }
    if (size > LOG_BUFFER_SIZE) {
        pr_err(LOGGING_PREFIX ": mmap failed, requested size is too large.\n");
        return -EINVAL;
    }


     // Instead of remapping here, we just tell the kernel that our
    // ctl_vm_ops struct will handle any faults in this VMA.
    vma->vm_ops = &ctl_vm_ops;
    vm_flags_set(vma, VM_IO | VM_MIXEDMAP);

    // Modify the page protection flags to mark the memory region as
    // non-cacheable. This resolves conflicts between kernel and user
    // memory attributes and allows the mapping to succeed.
    //vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
#if 0
    if (remap_vmalloc_range(vma, log_buffer, 0)) {
        pr_warn(LOGGING_PREFIX ": remap_vmalloc_range failed.\n");
        return -EAGAIN;
    }
#endif

#if 0

    vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);

    // Calculate the starting PFN (Page Frame Number) based on offset
    unsigned long pfn = virt_to_pfn(log_buffer + offset);

    // Remap the physical pages to the user VMA
    // This allows shared read/write access by default
    if (remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot)) {
        printk(KERN_ERR "mmap: remap_pfn_range failed\n");
        return -EAGAIN;
    }
#endif

    pr_info(LOGGING_PREFIX ": Successfully mapped buffer to userspace.\n");
    return 0;
}




