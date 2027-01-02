// SPDX-License-Identifier: GPL-2.0-only
/*
 * Innioasis Y1 (MT6572) Hardware Video Decoder (/dev/Vcodec)
 *
 * Minimal MT6572 VDEC/VENC platform driver exposing the ioctl/mmap ABI used
 * by the stock MediaTek libvcodecdrv.so H.264 decoder stack:
 *   - VDEC/VENC register mmap (0x14017000 / 0x14016000)
 *   - SPM VDEC MTCMOS power-on, MMSYS clock ungating, SMI M4U bypass
 *   - level-low VDEC/VENC interrupt ack + waitqueue + completion flags
 *   - CMA buffer allocation/mmap for physical-address DMA buffers
 */
#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include "y1_spm.h"

#define Y1_VDEC_PHYS		0x14017000UL
#define Y1_VENC_PHYS		0x14016000UL
#define Y1_VDEC_MAP_SIZE	0x1020UL
#define Y1_VENC_MAP_SIZE	0x1000UL

#define VDEC_INT_STA		0x10
#define VDEC_INT_ACK		0x0c
#define VENC_INT_ACK		0x678

#define MMSYS_CG_CON0		0x100
#define MMSYS_CG_CLR0		0x108
#define MMSYS_VDEC_CG_MASK	(BIT(0) | BIT(1) | BIT(19))

#define SMI_SECUR_CON_0		0x5c0

/* Stock MT6572 videocodec kernel driver ioctl numbers (size field = 4). */
#define Y1_VCODEC_WAITSIR			0x40044d0bUL
#define Y1_VCODEC_LOCKHW			0x40044d0dUL
#define Y1_VCODEC_PMEM_FLUSH			0x40044d10UL
#define Y1_VCODEC_PMEM_CLEAN			0x40044d11UL
#define Y1_VCODEC_INC_SYSRAM_USER		0x40044d13UL
#define Y1_VCODEC_DEC_SYSRAM_USER		0x40044d14UL
#define Y1_VCODEC_INC_ENC_EMI_USER		0x40044d15UL
#define Y1_VCODEC_DEC_ENC_EMI_USER		0x40044d16UL
#define Y1_VCODEC_INC_DEC_EMI_USER		0x40044d17UL
#define Y1_VCODEC_DEC_DEC_EMI_USER		0x40044d18UL
#define Y1_VCODEC_INITHWLOCK			0x40044d20UL
#define Y1_VCODEC_DEINITHWLOCK			0x40044d21UL
#define Y1_VCODEC_ALLOC_NON_CACHE_BUFFER	0x40044d22UL
#define Y1_VCODEC_FREE_NON_CACHE_BUFFER		0x40044d23UL
#define Y1_VCODEC_SET_THREAD_ID			0x40044d24UL
#define Y1_VCODEC_SET_SYSRAM_INFO		0x40044d25UL
#define Y1_VCODEC_GET_SYSRAM_INFO		0x40044d26UL
#define Y1_VCODEC_INC_PWR_USER			0x40044d27UL
#define Y1_VCODEC_DEC_PWR_USER			0x40044d28UL
#define Y1_VCODEC_GET_CPU_LOADING_INFO		0x40044d29UL
#define Y1_VCODEC_GET_CORE_LOADING		0x40044d30UL
#define Y1_VCODEC_GET_CORE_NUMBER		0x40044d31UL
#define Y1_VCODEC_SET_CPU_OPP_LIMIT		0x40044d32UL

#define Y1_SWIP_MAP_OFFSET			0x07fff000UL
#define Y1_SWIP_MAP_SIZE			0x2000UL
#define Y1_SWIP_MAGIC_OFFSET			0x1008UL
#define Y1_SWIP_MAGIC				0x6572U

/* Custom ioctls used by the Bionic y1_vdec_hw helper. */
struct y1_vdec_alloc_req {
	__u32 size;
	__u32 align;
	__u32 pa;
	__u32 size_out;
};

#define Y1_VDEC_IOC_ALLOC	_IOWR('Y', 0x01, struct y1_vdec_alloc_req)
#define Y1_VDEC_IOC_FREE	_IOWR('Y', 0x02, struct y1_vdec_alloc_req)

/* VAL_MEMORY_T used by the stock non-cache buffer ioctls. */
struct y1_vcodec_memory {
	__u32 mem_type;
	__u32 mem_size;
	__u32 mem_va;
	__u32 mem_pa;
	__u32 alignment;
	__u32 align_va;
	__u32 align_pa;
	__u32 mem_codec;
	__u32 reserved;
	__u32 reserved_size;
};

/* VCODEC_OAL_HW_REGISTER_T (16 bytes). */
struct y1_vcodec_hw_register {
	__u32 completed;
	__u32 timeout;
	__u32 num_regs;
	__u32 status_ptr;
};

struct y1_vdec;
struct y1_vdec_file;

struct y1_vdec_alloc {
	struct list_head node;
	struct y1_vdec_file *owner;
	void *kva;
	dma_addr_t pa;
	size_t size;
};

struct y1_vdec_file {
	struct y1_vdec *v;
};

struct y1_vdec {
	struct device *dev;
	void __iomem *vdec;
	void __iomem *venc;
	void __iomem *mmsys;
	void __iomem *smi;
	int vdec_irq;
	int venc_irq;

	dev_t devno;
	struct cdev cdev;
	struct class *class;
	struct device *char_dev;

	struct mutex lock;		/* protects allocs and lock/flag setup */
	struct mutex wait_lock;		/* serializes WAIT_ISR */
	spinlock_t flag_lock;		/* protects pinned completion flags */
	struct list_head allocs;
	u32 power_users;
	u32 enc_emi_users;
	u32 dec_emi_users;
	u32 sysram_users;
	u32 sysram_info[4];

	void *swip_kva;
	dma_addr_t swip_pa;

	atomic_t isr_seq;
	u32 isr_seen;
	wait_queue_head_t isr_wq;

	bool flags_valid;
	struct y1_vdec_file *flags_owner;
	struct page *flag_pages[2];
	void *flag_kva[2];
	unsigned int flag_npages;
	unsigned int flag_page_off;

	u64 dma_mask;
};

static void y1_vdec_write_flag_word(struct y1_vdec *v, unsigned int byte_off,
				    u32 val)
{
	unsigned int idx = v->flag_page_off + byte_off;
	unsigned int pg = idx >> PAGE_SHIFT;
	unsigned int off = idx & (PAGE_SIZE - 1);
	u32 *p;

	if (pg >= v->flag_npages || !v->flag_kva[pg])
		return;
	p = (u32 *)((char *)v->flag_kva[pg] + off);
	WRITE_ONCE(*p, val);
}

static bool y1_vdec_set_flags(struct y1_vdec *v, u32 completed, u32 timeout)
{
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&v->flag_lock, flags);
	valid = v->flags_valid;
	if (valid) {
		y1_vdec_write_flag_word(v, 0, completed);
		y1_vdec_write_flag_word(v, 4, timeout);
	}
	spin_unlock_irqrestore(&v->flag_lock, flags);
	return valid;
}

static void y1_vdec_clear_flags_locked(struct y1_vdec *v)
{
	struct page *pages[2] = { NULL, NULL };
	unsigned long flags;
	int i, n;

	spin_lock_irqsave(&v->flag_lock, flags);
	n = v->flag_npages;
	for (i = 0; i < n; i++)
		pages[i] = v->flag_pages[i];
	v->flags_valid = false;
	v->flag_npages = 0;
	v->flag_pages[0] = NULL;
	v->flag_pages[1] = NULL;
	v->flag_kva[0] = NULL;
	v->flag_kva[1] = NULL;
	v->flag_page_off = 0;
	v->flags_owner = NULL;
	spin_unlock_irqrestore(&v->flag_lock, flags);

	for (i = 0; i < n; i++)
		if (pages[i])
			unpin_user_page(pages[i]);
}

static irqreturn_t y1_vdec_irq(int irq, void *data)
{
	struct y1_vdec *v = data;
	u32 sta = readl(v->vdec + VDEC_INT_STA);

	if (sta)
		writel(sta, v->vdec + VDEC_INT_ACK);
	writel(1, v->venc + VENC_INT_ACK);
	dev_info_ratelimited(v->dev, "VDEC IRQ sta=0x%08x\n", sta);

	if (y1_vdec_set_flags(v, 1, 0)) {
		atomic_inc(&v->isr_seq);
		wake_up_interruptible_all(&v->isr_wq);
	}
	return IRQ_HANDLED;
}

static int y1_vdec_wait_isr(struct y1_vdec *v, unsigned long arg)
{
	u32 buf[8];
	u32 timeout = 1000;
	long waited;
	int ret;

	if (!READ_ONCE(v->flags_valid))
		return -EFAULT;

	if (arg) {
		if (copy_from_user(buf, (void __user *)arg, sizeof(buf)))
			return -EFAULT;
		/* VAL_ISR_T.u4TimeoutMs is at +24; also accept +8 layout. */
		if (buf[6] >= 1 && buf[6] <= 60000)
			timeout = buf[6];
		else if (buf[2] >= 1 && buf[2] <= 60000)
			timeout = buf[2];
	}

	mutex_lock(&v->wait_lock);
	y1_vdec_set_flags(v, 0, 0);
	v->isr_seen = atomic_read(&v->isr_seq);
	waited = wait_event_interruptible_timeout(v->isr_wq,
			atomic_read(&v->isr_seq) != v->isr_seen,
			msecs_to_jiffies(timeout));
	if (waited > 0) {
		v->isr_seen = atomic_read(&v->isr_seq);
		ret = 0;
	} else if (waited == 0) {
		ret = -2;	/* vendor returns -2 on timeout */
	} else {
		ret = -ERESTARTSYS;
	}
	mutex_unlock(&v->wait_lock);

	if (ret == 0)
		y1_vdec_set_flags(v, 1, 0);
	else if (ret == -2) {
		y1_vdec_set_flags(v, 0, 1);
		dev_warn_ratelimited(v->dev, "VDEC interrupt timeout\n");
	}
	return ret;
}

static void *y1_vdec_page_kva(struct y1_vdec *v, struct page *page)
{
	phys_addr_t pa = page_to_phys(page);
	struct y1_vdec_alloc *a;

	list_for_each_entry(a, &v->allocs, node) {
		if (pa >= (phys_addr_t)a->pa &&
		    pa < (phys_addr_t)a->pa + a->size)
			return (char *)a->kva + (pa - (phys_addr_t)a->pa);
	}
	return page_address(page);
}

static int y1_vdec_init_hwlock(struct y1_vdec *v, struct y1_vdec_file *f,
			       unsigned long arg)
{
	struct y1_vcodec_hw_register hw;
	struct page *pages[2] = { NULL, NULL };
	void *kva[2] = { NULL, NULL };
	unsigned long start, page_start;
	unsigned int page_off;
	int npages, pinned, i;

	if (copy_from_user(&hw, (void __user *)arg, sizeof(hw)))
		return -EFAULT;

	start = arg;
	page_off = start & (PAGE_SIZE - 1);
	page_start = start & PAGE_MASK;
	npages = (page_off + 8 + PAGE_SIZE - 1) >> PAGE_SHIFT;
	if (npages < 1 || npages > 2)
		return -EINVAL;

	mutex_lock(&v->lock);
	y1_vdec_clear_flags_locked(v);

	pinned = pin_user_pages_fast(page_start, npages, FOLL_WRITE, pages);
	if (pinned != npages) {
		for (i = 0; i < pinned; i++)
			unpin_user_page(pages[i]);
		mutex_unlock(&v->lock);
		dev_err(v->dev, "VDEC flag pin failed (%d/%d)\n", pinned, npages);
		return -EFAULT;
	}

	for (i = 0; i < npages; i++) {
		kva[i] = y1_vdec_page_kva(v, pages[i]);
		if (!kva[i]) {
			for (; i >= 0; i--)
				unpin_user_page(pages[i]);
			mutex_unlock(&v->lock);
			return -ENOMEM;
		}
	}

	spin_lock_irq(&v->flag_lock);
	v->flag_page_off = page_off;
	v->flag_npages = npages;
	for (i = 0; i < npages; i++) {
		v->flag_pages[i] = pages[i];
		v->flag_kva[i] = kva[i];
	}
	v->flags_owner = f;
	v->flags_valid = true;
	spin_unlock_irq(&v->flag_lock);
	mutex_unlock(&v->lock);

	dev_info(v->dev, "VDEC lock flags=%lx pages=%d regs=%u\n",
		 arg, npages, hw.num_regs);
	return 0;
}

static struct y1_vdec_alloc *y1_vdec_alloc_buffer(struct y1_vdec *v,
						  struct y1_vdec_file *f,
						  size_t size, u32 align)
{
	struct y1_vdec_alloc *a;
	dma_addr_t pa = 0;
	void *kva;
	size_t alloc_size;

	if (!size || size > (64U * 1024U * 1024U))
		return ERR_PTR(-EINVAL);
	if (align > PAGE_SIZE)
		return ERR_PTR(-EINVAL);
	alloc_size = PAGE_ALIGN(size);

	kva = dma_alloc_coherent(v->dev, alloc_size, &pa, GFP_KERNEL);
	if (!kva) {
		dev_err_ratelimited(v->dev, "dma_alloc_coherent(%zu) failed\n", alloc_size);
		return ERR_PTR(-ENOMEM);
	}
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a) {
		dma_free_coherent(v->dev, alloc_size, kva, pa);
		return ERR_PTR(-ENOMEM);
	}
	a->owner = f;
	a->kva = kva;
	a->pa = pa;
	a->size = alloc_size;

	mutex_lock(&v->lock);
	list_add_tail(&a->node, &v->allocs);
	mutex_unlock(&v->lock);
	return a;
}

static void y1_vdec_free_buffer_locked(struct y1_vdec *v,
				       struct y1_vdec_alloc *a)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&v->flag_lock, flags);
	if (v->flags_valid) {
		for (i = 0; i < v->flag_npages; i++) {
			char *p = v->flag_kva[i];
			if (p && p >= (char *)a->kva &&
			    p < (char *)a->kva + a->size) {
				v->flags_valid = false;
				break;
			}
		}
	}
	spin_unlock_irqrestore(&v->flag_lock, flags);
	list_del(&a->node);
	dma_free_coherent(v->dev, a->size, a->kva, a->pa);
	kfree(a);
}

static long y1_vdec_ioctl(struct file *filp, unsigned int cmd,
			  unsigned long arg)
{
	struct y1_vdec_file *f = filp->private_data;
	struct y1_vdec *v = f->v;
	int ret = 0;

	switch (cmd) {
	case Y1_VCODEC_INC_PWR_USER:
		mutex_lock(&v->lock);
		v->power_users++;
		mutex_unlock(&v->lock);
		return 0;
	case Y1_VCODEC_DEC_PWR_USER:
		mutex_lock(&v->lock);
		if (v->power_users)
			v->power_users--;
		mutex_unlock(&v->lock);
		return 0;
	case Y1_VCODEC_WAITSIR:
		return y1_vdec_wait_isr(v, arg);
	case Y1_VCODEC_LOCKHW:
	case Y1_VCODEC_SET_THREAD_ID:
	case Y1_VCODEC_PMEM_FLUSH:
	case Y1_VCODEC_PMEM_CLEAN:
	case Y1_VCODEC_SET_CPU_OPP_LIMIT:
		return 0;
	case Y1_VCODEC_INC_SYSRAM_USER:
	case Y1_VCODEC_DEC_SYSRAM_USER:
	case Y1_VCODEC_INC_ENC_EMI_USER:
	case Y1_VCODEC_DEC_ENC_EMI_USER:
	case Y1_VCODEC_INC_DEC_EMI_USER:
	case Y1_VCODEC_DEC_DEC_EMI_USER: {
		u32 *counter;
		u32 val;

		if (cmd == Y1_VCODEC_INC_SYSRAM_USER ||
		    cmd == Y1_VCODEC_DEC_SYSRAM_USER)
			counter = &v->sysram_users;
		else if (cmd == Y1_VCODEC_INC_ENC_EMI_USER ||
			 cmd == Y1_VCODEC_DEC_ENC_EMI_USER)
			counter = &v->enc_emi_users;
		else
			counter = &v->dec_emi_users;
		mutex_lock(&v->lock);
		if (cmd == Y1_VCODEC_INC_SYSRAM_USER ||
		    cmd == Y1_VCODEC_INC_ENC_EMI_USER ||
		    cmd == Y1_VCODEC_INC_DEC_EMI_USER)
			(*counter)++;
		else if (*counter)
			(*counter)--;
		val = *counter;
		mutex_unlock(&v->lock);
		return copy_to_user((void __user *)arg, &val, sizeof(val)) ?
			-EFAULT : 0;
	}
	case Y1_VCODEC_SET_SYSRAM_INFO:
		return copy_from_user(v->sysram_info, (void __user *)arg,
				      sizeof(v->sysram_info)) ? -EFAULT : 0;
	case Y1_VCODEC_GET_SYSRAM_INFO:
		return copy_to_user((void __user *)arg, v->sysram_info,
				    sizeof(v->sysram_info)) ? -EFAULT : 0;
	case Y1_VCODEC_GET_CPU_LOADING_INFO: {
		u32 info[4] = { 0, 0, 0, 0 };
		return copy_to_user((void __user *)arg, info, sizeof(info)) ?
			-EFAULT : 0;
	}
	case Y1_VCODEC_GET_CORE_LOADING:
	case Y1_VCODEC_GET_CORE_NUMBER: {
		u32 nr = 2;
		return copy_to_user((void __user *)arg, &nr, sizeof(nr)) ?
			-EFAULT : 0;
	}
	case Y1_VCODEC_INITHWLOCK:
		return y1_vdec_init_hwlock(v, f, arg);
	case Y1_VCODEC_DEINITHWLOCK:
		mutex_lock(&v->lock);
		y1_vdec_clear_flags_locked(v);
		mutex_unlock(&v->lock);
		return 0;
	case Y1_VDEC_IOC_ALLOC: {
		struct y1_vdec_alloc_req req;
		struct y1_vdec_alloc *a;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		a = y1_vdec_alloc_buffer(v, f, req.size, req.align);
		if (IS_ERR(a))
			return PTR_ERR(a);
		req.pa = (__u32)a->pa;
		req.size_out = (__u32)a->size;
		if (copy_to_user((void __user *)arg, &req, sizeof(req))) {
			mutex_lock(&v->lock);
			y1_vdec_free_buffer_locked(v, a);
			mutex_unlock(&v->lock);
			return -EFAULT;
		}
		return 0;
	}
	case Y1_VDEC_IOC_FREE: {
		struct y1_vdec_alloc_req req;
		struct y1_vdec_alloc *a, *tmp;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		mutex_lock(&v->lock);
		list_for_each_entry_safe(a, tmp, &v->allocs, node) {
			if (a->owner == f && (__u32)a->pa == req.pa) {
				y1_vdec_free_buffer_locked(v, a);
				mutex_unlock(&v->lock);
				return 0;
			}
		}
		mutex_unlock(&v->lock);
		return -ENOENT;
	}
	case Y1_VCODEC_ALLOC_NON_CACHE_BUFFER: {
		struct y1_vcodec_memory mem;
		struct y1_vdec_alloc *a;

		if (copy_from_user(&mem, (void __user *)arg, sizeof(mem)))
			return -EFAULT;
		a = y1_vdec_alloc_buffer(v, f, mem.mem_size,
					 mem.alignment ? mem.alignment : 1);
		if (IS_ERR(a))
			return PTR_ERR(a);
		mem.mem_pa = (__u32)a->pa;
		mem.reserved_size = (__u32)(uintptr_t)a->kva;
		if (copy_to_user((void __user *)arg, &mem, sizeof(mem))) {
			mutex_lock(&v->lock);
			y1_vdec_free_buffer_locked(v, a);
			mutex_unlock(&v->lock);
			return -EFAULT;
		}
		return 0;
	}
	case Y1_VCODEC_FREE_NON_CACHE_BUFFER: {
		struct y1_vcodec_memory mem;
		struct y1_vdec_alloc *a, *tmp;
		bool found = false;

		if (copy_from_user(&mem, (void __user *)arg, sizeof(mem)))
			return -EFAULT;
		mutex_lock(&v->lock);
		list_for_each_entry_safe(a, tmp, &v->allocs, node) {
			if ((__u32)a->pa == mem.mem_pa ||
			    (__u32)(uintptr_t)a->kva == mem.reserved_size) {
				y1_vdec_free_buffer_locked(v, a);
				found = true;
				break;
			}
		}
		mutex_unlock(&v->lock);
		if (!found)
			return -ENOENT;
		mem.mem_pa = 0;
		mem.reserved_size = 0;
		return copy_to_user((void __user *)arg, &mem, sizeof(mem)) ?
			-EFAULT : 0;
	}
	default:
		dev_info_ratelimited(v->dev, "unhandled ioctl 0x%x\n", cmd);
		ret = -ENOTTY;
		break;
	}
	return ret;
}

static int y1_vdec_open(struct inode *inode, struct file *filp)
{
	struct y1_vdec *v = container_of(inode->i_cdev, struct y1_vdec, cdev);
	struct y1_vdec_file *f;

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->v = v;
	filp->private_data = f;
	return 0;
}

static int y1_vdec_release(struct inode *inode, struct file *filp)
{
	struct y1_vdec_file *f = filp->private_data;
	struct y1_vdec *v;
	struct y1_vdec_alloc *a, *tmp;

	if (!f)
		return 0;
	v = f->v;
	mutex_lock(&v->lock);
	if (v->flags_owner == f)
		y1_vdec_clear_flags_locked(v);
	list_for_each_entry_safe(a, tmp, &v->allocs, node) {
		if (a->owner == f)
			y1_vdec_free_buffer_locked(v, a);
	}
	mutex_unlock(&v->lock);
	kfree(f);
	return 0;
}

static int y1_vdec_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct y1_vdec_file *f = filp->private_data;
	struct y1_vdec *v = f->v;
	unsigned long off = (unsigned long)vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;
	struct y1_vdec_alloc *a;

	if (!len)
		return -EINVAL;

	if (off == Y1_SWIP_MAP_OFFSET && len <= Y1_SWIP_MAP_SIZE &&
	    v->swip_kva) {
		vma->vm_pgoff = 0;
		return dma_mmap_coherent(v->dev, vma, v->swip_kva,
					 v->swip_pa, len);
	}

	if ((off >= Y1_VENC_PHYS &&
	     off + len <= Y1_VENC_PHYS + PAGE_ALIGN(Y1_VENC_MAP_SIZE)) ||
	    (off >= Y1_VDEC_PHYS &&
	     off + len <= Y1_VDEC_PHYS + PAGE_ALIGN(Y1_VDEC_MAP_SIZE))) {
		vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
		if (remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff, len,
				    vma->vm_page_prot))
			return -EAGAIN;
		return 0;
	}

	mutex_lock(&v->lock);
	list_for_each_entry(a, &v->allocs, node) {
		if (off >= (unsigned long)a->pa &&
		    off + len <= (unsigned long)a->pa + a->size) {
			unsigned long delta = off - (unsigned long)a->pa;
			int ret;

			/* arm_dma_mmap() treats vma->vm_pgoff as an offset inside
			 * the DMA buffer, so clear it after decoding the PA. */
			vma->vm_pgoff = 0;
			ret = dma_mmap_coherent(v->dev, vma,
						(char *)a->kva + delta,
						a->pa + delta, len);
			mutex_unlock(&v->lock);
			return ret;
		}
	}
	mutex_unlock(&v->lock);
	return -EINVAL;
}

static const struct file_operations y1_vdec_fops = {
	.owner		= THIS_MODULE,
	.open		= y1_vdec_open,
	.release	= y1_vdec_release,
	.unlocked_ioctl	= y1_vdec_ioctl,
	.mmap		= y1_vdec_mmap,
	.llseek		= noop_llseek,
};

static int y1_vdec_probe(struct platform_device *pdev)
{
	static const unsigned int bypass_ports[] = { 6, 12, 13, 14, 15 };
	struct device *dev = &pdev->dev;
	struct y1_vdec *v;
	u32 sta, cg, sec0, sec1;
	int ret, i;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	v->dev = dev;
	v->dma_mask = DMA_BIT_MASK(32);
	dev->dma_mask = &v->dma_mask;
	dev->coherent_dma_mask = DMA_BIT_MASK(32);

	v->vdec = devm_platform_ioremap_resource_byname(pdev, "vdec");
	if (IS_ERR(v->vdec)) {
		dev_err(dev, "failed to map vdec registers\n");
		return PTR_ERR(v->vdec);
	}
	v->venc = devm_platform_ioremap_resource_byname(pdev, "venc");
	if (IS_ERR(v->venc)) {
		dev_err(dev, "failed to map venc registers\n");
		return PTR_ERR(v->venc);
	}
	v->mmsys = devm_platform_ioremap_resource_byname(pdev, "mmsys");
	if (IS_ERR(v->mmsys)) {
		dev_err(dev, "failed to map mmsys registers\n");
		return PTR_ERR(v->mmsys);
	}
	v->smi = devm_platform_ioremap_resource_byname(pdev, "smi-common-ao");
	if (IS_ERR(v->smi)) {
		dev_err(dev, "failed to map smi registers\n");
		return PTR_ERR(v->smi);
	}

	v->swip_kva = dma_alloc_coherent(dev, Y1_SWIP_MAP_SIZE,
					 &v->swip_pa, GFP_KERNEL);
	if (!v->swip_kva) {
		dev_err(dev, "failed to allocate SWIP page\n");
		return -ENOMEM;
	}
	memset(v->swip_kva, 0, Y1_SWIP_MAP_SIZE);
	*(u32 *)((char *)v->swip_kva + Y1_SWIP_MAGIC_OFFSET) = Y1_SWIP_MAGIC;

	v->vdec_irq = platform_get_irq_byname(pdev, "vdec");
	if (v->vdec_irq < 0)
		return v->vdec_irq;
	v->venc_irq = platform_get_irq_byname(pdev, "venc");
	if (v->venc_irq < 0)
		return v->venc_irq;

	mutex_init(&v->lock);
	mutex_init(&v->wait_lock);
	spin_lock_init(&v->flag_lock);
	INIT_LIST_HEAD(&v->allocs);
	init_waitqueue_head(&v->isr_wq);
	atomic_set(&v->isr_seq, 0);
	platform_set_drvdata(pdev, v);

	ret = y1_spm_vdec_power_on();
	if (ret) {
		dev_err(dev, "VDEC SPM power-on failed: %d\n", ret);
		return ret;
	}

	cg = readl(v->mmsys + MMSYS_CG_CON0);
	writel(MMSYS_VDEC_CG_MASK, v->mmsys + MMSYS_CG_CLR0);
	sec0 = readl(v->smi + SMI_SECUR_CON_0);
	sec1 = readl(v->smi + SMI_SECUR_CON_0 + 4);
	for (i = 0; i < ARRAY_SIZE(bypass_ports); i++) {
		unsigned int port = bypass_ports[i];
		unsigned int shift = (port & 7) * 4;
		void __iomem *reg = v->smi + SMI_SECUR_CON_0 + (port >> 3) * 4;
		u32 val = readl(reg);

		val &= ~(0xfu << shift);
		val |= 0x6u << shift;	/* secure=0, domain=3, virtual=0 */
		writel(val, reg);
	}

	sta = readl(v->vdec + VDEC_INT_STA);
	if (sta)
		writel(sta, v->vdec + VDEC_INT_ACK);
	writel(1, v->venc + VENC_INT_ACK);

	ret = alloc_chrdev_region(&v->devno, 0, 1, "Vcodec");
	if (ret) {
		dev_err(dev, "chrdev region failed: %d\n", ret);
		return ret;
	}
	cdev_init(&v->cdev, &y1_vdec_fops);
	v->cdev.owner = THIS_MODULE;
	ret = cdev_add(&v->cdev, v->devno, 1);
	if (ret)
		goto err_region;
	v->class = class_create("y1_vdec");
	if (IS_ERR(v->class)) {
		ret = PTR_ERR(v->class);
		goto err_cdev;
	}
	v->char_dev = device_create(v->class, dev, v->devno, NULL, "Vcodec");
	if (IS_ERR(v->char_dev)) {
		ret = PTR_ERR(v->char_dev);
		goto err_class;
	}

	ret = devm_request_irq(dev, v->vdec_irq, y1_vdec_irq, 0, "Vcodec", v);
	if (ret) {
		dev_err(dev, "VDEC IRQ %d request failed: %d\n", v->vdec_irq, ret);
		goto err_dev;
	}
	ret = devm_request_irq(dev, v->venc_irq, y1_vdec_irq, 0, "Vcodec", v);
	if (ret) {
		dev_err(dev, "VENC IRQ %d request failed: %d\n", v->venc_irq, ret);
		goto err_dev;
	}

	dev_info(dev, "Y1 VDEC ready: irq=%d/%d cg0=0x%08x smi_secur=0x%08x/0x%08x\n",
		 v->vdec_irq, v->venc_irq, cg,
		 readl(v->smi + SMI_SECUR_CON_0),
		 readl(v->smi + SMI_SECUR_CON_0 + 4));
	return 0;

err_dev:
	device_destroy(v->class, v->devno);
err_class:
	class_destroy(v->class);
err_cdev:
	cdev_del(&v->cdev);
err_region:
	unregister_chrdev_region(v->devno, 1);
	return ret;
}

static void y1_vdec_remove(struct platform_device *pdev)
{
	struct y1_vdec *v = platform_get_drvdata(pdev);

	if (v->swip_kva)
		dma_free_coherent(v->dev, Y1_SWIP_MAP_SIZE, v->swip_kva,
				  v->swip_pa);
	device_destroy(v->class, v->devno);
	class_destroy(v->class);
	cdev_del(&v->cdev);
	unregister_chrdev_region(v->devno, 1);
}

static const struct of_device_id y1_vdec_of_match[] = {
	{ .compatible = "innioasis,y1-vdec" },
	{ }
};
MODULE_DEVICE_TABLE(of, y1_vdec_of_match);

static struct platform_driver y1_vdec_driver = {
	.probe	= y1_vdec_probe,
	.remove	= y1_vdec_remove,
	.driver	= {
		.name		= "y1-vdec",
		.of_match_table	= y1_vdec_of_match,
	},
};
module_platform_driver(y1_vdec_driver);

MODULE_DESCRIPTION("Innioasis Y1 MT6572 /dev/Vcodec VDEC/VENC driver");
MODULE_LICENSE("GPL");
