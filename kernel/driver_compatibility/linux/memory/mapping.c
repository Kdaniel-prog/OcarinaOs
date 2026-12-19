/* kernel/driver_compatibility/linux/memory/mapping.c — mmap of Linux files: vm_area_struct, the driver's mmap and fault handlers, remap_pfn_range (see docs/drivers/linux-driver-compatibility.md, "Files and device nodes"). */
#include <linux/mm.h>
#include <linux/xarray.h>
#include <linux/interval_tree_generic.h>
#include <linux/slab.h>
#include <linux/file.h>
#include <asm/set_memory.h>
#include <drm/drm_cache.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

/* An area's addresses are offsets from here: the user address differs per process and the driver only needs offsets. */
#define MAPPING_AREA_START (1UL << 32)

/* One mmap: the area the driver set up and the frames it installed, by page index, each with its memory type. */
struct shim_mapping {
    struct vm_area_struct area;
    struct xarray         frames;          /* page index -> xa_mk_value(physical address | _PAGE_CACHE_MASK bits) */
    unsigned long         linear_frame;    /* remap_pfn_range of the whole area: pfn of page 0, or 0 */
    unsigned long         linear_memory_type;   /* its _PAGE_CACHE_MASK bits */
};

static struct mm_struct mapping_memory;    /* vm_mm of every area; drivers only check its locks */

static unsigned long area_first_page(struct vm_area_struct *area)
{
    return area->vm_pgoff;
}

static unsigned long area_last_page(struct vm_area_struct *area)
{
    return area->vm_pgoff + vma_pages(area) - 1;
}

/* mm/interval_tree.c: a file's areas by file page range, so unmap_mapping_range finds them in O(log n). */
INTERVAL_TREE_DEFINE(struct vm_area_struct, shared.rb, unsigned long, shared.rb_subtree_last, area_first_page,
                     area_last_page, static, mapping_tree)

static struct shim_mapping *mapping_of(struct vm_area_struct *area)
{
    return container_of(area, struct shim_mapping, area);
}

pgprot_t vm_get_page_prot(vm_flags_t flags)
{
    return (flags & VM_WRITE) ? PAGE_SHARED : PAGE_READONLY;
}

/* The page attribute table the bootloader (Limine) programs and the kernel keeps (kernel/mm/vmm.c). */
static const unsigned long cache_mode_bits[_PAGE_CACHE_MODE_NUM] = {
    [_PAGE_CACHE_MODE_WB] = 0,                   [_PAGE_CACHE_MODE_WC] = _PAGE_PAT | _PAGE_PWT,
    [_PAGE_CACHE_MODE_UC_MINUS] = _PAGE_PCD,     [_PAGE_CACHE_MODE_UC] = _PAGE_PCD | _PAGE_PWT,
    [_PAGE_CACHE_MODE_WT] = _PAGE_PWT,           [_PAGE_CACHE_MODE_WP] = _PAGE_PAT,
};

unsigned long cachemode2protval(enum page_cache_mode mode)
{
    return cache_mode_bits[mode];
}

pgprot_t pgprot_writecombine(pgprot_t protection)
{
    return __pgprot((pgprot_val(protection) & ~_PAGE_CACHE_MASK) | cachemode2protval(_PAGE_CACHE_MODE_WC));
}

/* The direct map stays write-back; flushing the pages leaves no dirty line to overwrite device writes (see "Write-combining"). */
int set_pages_array_wc(struct page **pages, int count)
{
    drm_clflush_pages(pages, count);
    return 0;
}

int set_pages_array_uc(struct page **pages, int count)
{
    return set_pages_array_wc(pages, count);
}

int set_pages_array_wb(struct page **pages, int count)
{
    (void)pages;
    (void)count;
    return 0;
}

int set_pages_wb(struct page *page, int count)
{
    (void)page;
    (void)count;
    return 0;
}

/* dma_buf_mmap: the area now belongs to the exporter's file. */
void vma_set_file(struct vm_area_struct *area, struct file *file)
{
    get_file(file);
    swap(area->vm_file, file);
    fput(file);
}

static unsigned long memory_type(pgprot_t protection)
{
    return pgprot_val(protection) & _PAGE_CACHE_MASK;
}

static vm_fault_t frame_record(struct vm_area_struct *area, unsigned long address, unsigned long frame,
                               pgprot_t protection)
{
    unsigned long index = (address - area->vm_start) >> PAGE_SHIFT;
    unsigned long entry = (frame << PAGE_SHIFT) | memory_type(protection);
    if (address < area->vm_start || address >= area->vm_end)
        return VM_FAULT_SIGBUS;
    return xa_is_err(xa_store(&mapping_of(area)->frames, index, xa_mk_value(entry), GFP_KERNEL)) ? VM_FAULT_OOM
                                                                                                : VM_FAULT_NOPAGE;
}

vm_fault_t vmf_insert_pfn(struct vm_area_struct *area, unsigned long address, unsigned long frame)
{
    return frame_record(area, address, frame, area->vm_page_prot);
}

vm_fault_t vmf_insert_pfn_prot(struct vm_area_struct *area, unsigned long address, unsigned long frame,
                               pgprot_t protection)
{
    return frame_record(area, address, frame, protection);
}

/* A remap of the whole area is one number; smaller ones are recorded page by page. */
int remap_pfn_range(struct vm_area_struct *area, unsigned long address, unsigned long frame, unsigned long size,
                    pgprot_t protection)
{
    if (address == area->vm_start && size == area->vm_end - area->vm_start) {
        mapping_of(area)->linear_frame = frame;
        mapping_of(area)->linear_memory_type = memory_type(protection);
        return 0;
    }
    for (unsigned long offset = 0; offset < size; offset += PAGE_SIZE)
        if (frame_record(area, address + offset, frame + offset / PAGE_SIZE, protection) != VM_FAULT_NOPAGE)
            return -ENOMEM;
    return 0;
}

static void mapping_free(struct shim_mapping *mapping)
{
    struct vm_area_struct *area = &mapping->area;
    if (area->vm_file)
        fput(area->vm_file);
    xa_destroy(&mapping->frames);
    kfree(mapping);
}

/* mm/mmap.c mmap_region: the area takes a file reference, then the driver's mmap fills in its operations. */
int linux_compatibility_file_mmap(void *opaque, unsigned long offset, unsigned long length, void **mapping_out)
{
    struct file *file = opaque;
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return -ENOMEM;
    struct shim_mapping *mapping = file->f_op->mmap ? kzalloc(sizeof(*mapping), GFP_KERNEL) : NULL;
    int error = file->f_op->mmap ? -ENOMEM : -ENODEV;
    if (mapping) {
        struct vm_area_struct *area = &mapping->area;
        xa_init(&mapping->frames);
        area->vm_mm = &mapping_memory;
        area->vm_start = MAPPING_AREA_START;
        area->vm_end = MAPPING_AREA_START + PAGE_ALIGN(length);
        area->vm_pgoff = offset >> PAGE_SHIFT;
        vm_flags_init(area, VM_READ | VM_WRITE | VM_SHARED | VM_MAYREAD | VM_MAYWRITE | VM_MAYSHARE);
        area->vm_page_prot = vm_get_page_prot(area->vm_flags);
        area->vm_file = get_file(file);
        error = file->f_op->mmap(file, area);
        if (error)
            mapping_free(mapping);
        else
            mapping_tree_insert(area, &area->vm_file->f_mapping->i_mmap);
    }
    if (!error)
        *mapping_out = mapping;
    linux_compatibility_call_leave(task);
    return error;
}

/* The frame behind a page of the mapping with its PTE memory-type bits, asking the driver's fault handler the first time. */
unsigned long linux_compatibility_mapping_page(void *opaque, unsigned long page_index)
{
    struct shim_mapping *mapping = opaque;
    struct vm_area_struct *area = &mapping->area;
    if (page_index >= vma_pages(area))
        return 0;
    if (mapping->linear_frame)
        return ((mapping->linear_frame + page_index) << PAGE_SHIFT) | mapping->linear_memory_type;
    void *entry = xa_load(&mapping->frames, page_index);
    if (!entry && area->vm_ops && area->vm_ops->fault) {
        struct task_struct *task = linux_compatibility_call_enter();
        if (!task)
            return 0;
        unsigned long address = area->vm_start + page_index * PAGE_SIZE;
        struct vm_fault fault = { .vma = area, .gfp_mask = GFP_KERNEL, .pgoff = area->vm_pgoff + page_index,
                                  .address = address, .real_address = address,
                                  .flags = FAULT_FLAG_WRITE | FAULT_FLAG_USER };
        if (!(area->vm_ops->fault(&fault) & VM_FAULT_ERROR))
            entry = xa_load(&mapping->frames, page_index);
        linux_compatibility_call_leave(task);
    }
    return entry ? xa_to_value(entry) : 0;
}

void linux_compatibility_mapping_close(void *opaque)
{
    struct shim_mapping *mapping = opaque;
    struct vm_area_struct *area = &mapping->area;
    struct task_struct *task = linux_compatibility_call_enter();
    if (!task)
        return;   // a leaked mapping is safer than a driver close without a task
    mapping_tree_remove(area, &area->vm_file->f_mapping->i_mmap);
    if (area->vm_ops && area->vm_ops->close)
        area->vm_ops->close(area);
    mapping_free(mapping);
    linux_compatibility_call_leave(task);
}

/* Forgets the frames of every mapping of the range, so the next fault asks the driver again (see "Known limitations"). */
void unmap_mapping_range(struct address_space *file_mapping, loff_t start, loff_t length, int even_copies)
{
    (void)even_copies;
    unsigned long first = start >> PAGE_SHIFT;
    unsigned long last = length ? (unsigned long)(start + length - 1) >> PAGE_SHIFT : ULONG_MAX;
    struct vm_area_struct *area;
    for (area = mapping_tree_iter_first(&file_mapping->i_mmap, first, last); area;
         area = mapping_tree_iter_next(area, first, last)) {
        struct shim_mapping *mapping = mapping_of(area);
        unsigned long index;
        void *entry;
        mapping->linear_frame = 0;
        xa_for_each(&mapping->frames, index, entry)
            if (area->vm_pgoff + index >= first && area->vm_pgoff + index <= last)
                xa_erase(&mapping->frames, index);
    }
}
