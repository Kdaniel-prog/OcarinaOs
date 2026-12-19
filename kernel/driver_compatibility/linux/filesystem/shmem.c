/* kernel/driver_compatibility/linux/filesystem/shmem.c — shmem files behind GEM objects: zeroed pages made on first use and kept in the file's page cache (see docs/drivers/linux-driver-compatibility.md, "Files and device nodes"). */
#include <linux/shmem_fs.h>
#include <linux/pagemap.h>
#include <linux/pagevec.h>
#include <linux/swap.h>
#include <linux/mount.h>
#include <linux/slab.h>
#include "driver_compatibility/linux/internal.h"

static void shmem_inode_evict(struct inode *inode)
{
    struct folio *folio;
    unsigned long index;
    xa_for_each(&inode->i_mapping->i_pages, index, folio)
        folio_put(folio);
    xa_destroy(&inode->i_mapping->i_pages);
}

static const struct super_operations shmem_super_operations = { .evict_inode = shmem_inode_evict };
static struct file_system_type shmem_type = { .name = "shmem" };
static const struct file_operations shmem_file_operations;
static struct vfsmount *shmem_mount;

/* Nothing is reserved up front: pages come with shmem_read_folio_gfp, so an untouched object costs no memory. */
struct file *shmem_file_setup(const char *name, loff_t size, unsigned long flags)
{
    (void)flags;
    if (!shmem_mount) {
        struct vfsmount *mount = kern_mount(&shmem_type);
        if (IS_ERR(mount))
            return ERR_CAST(mount);
        mount->mnt_sb->s_op = &shmem_super_operations;
        shmem_mount = mount;
    }
    struct inode *inode = linux_compatibility_inode_create(shmem_mount->mnt_sb);
    if (!inode)
        return ERR_PTR(-ENOMEM);
    inode->i_mode = S_IFREG | S_IRWXUGO;
    inode->i_size = size;
    struct file *file = alloc_file_pseudo(inode, shmem_mount, name, O_RDWR, &shmem_file_operations);
    if (IS_ERR(file))
        iput(inode);
    return file;
}

/* GEM's huge-page mount (gemfs) is never created, so every object lives on the one shmem mount. */
struct file *shmem_file_setup_with_mnt(struct vfsmount *mount, const char *name, loff_t size, unsigned long flags)
{
    (void)mount;
    return shmem_file_setup(name, size, flags);
}

static void page_cache_remove(struct address_space *mapping, pgoff_t index, struct folio *folio)
{
    xa_erase(&mapping->i_pages, index);
    mapping->nrpages--;
    folio_put(folio);
}

/* Whole pages in [start, end] leave the file (drm_gem_shmem_purge); a page still mapped keeps its other references. */
void shmem_truncate_range(struct inode *inode, loff_t start, loff_t end)
{
    struct address_space *mapping = inode->i_mapping;
    pgoff_t first = DIV_ROUND_UP(start, PAGE_SIZE);
    pgoff_t beyond = end == -1 ? ULONG_MAX : (pgoff_t)(end + 1) >> PAGE_SHIFT;
    struct folio *folio;
    unsigned long index;
    if (first < beyond)
        xa_for_each_range(&mapping->i_pages, index, folio, first, end == -1 ? ULONG_MAX : beyond - 1)
            page_cache_remove(mapping, index, folio);
}

/* Drops the pages in [start, end] that only the page cache holds; returns how many went. */
unsigned long invalidate_mapping_pages(struct address_space *mapping, pgoff_t start, pgoff_t end)
{
    struct folio *folio;
    unsigned long index, dropped = 0;
    xa_for_each_range(&mapping->i_pages, index, folio, start, end) {
        if (folio_ref_count(folio) != 1)
            continue;
        page_cache_remove(mapping, index, folio);
        dropped++;
    }
    return dropped;
}

/* The page cache holds one reference to each page; the caller gets another. */
struct folio *shmem_read_folio_gfp(struct address_space *mapping, pgoff_t index, gfp_t flags)
{
    struct folio *folio = xa_load(&mapping->i_pages, index);
    if (!folio) {
        struct page *page = alloc_page(flags | __GFP_ZERO);
        if (!page)
            return ERR_PTR(-ENOMEM);
        folio = page_folio(page);
        int error = xa_err(xa_store(&mapping->i_pages, index, folio, GFP_KERNEL));
        if (error) {
            folio_put(folio);
            return ERR_PTR(error);
        }
        mapping->nrpages++;
    }
    folio_get(folio);
    return folio;
}

struct page *shmem_read_mapping_page_gfp(struct address_space *mapping, pgoff_t index, gfp_t flags)
{
    struct folio *folio = shmem_read_folio_gfp(mapping, index, flags);
    return IS_ERR(folio) ? ERR_CAST(folio) : folio_file_page(folio, index);
}

/* There is no swap device behind shim pages: write-out fails and the caller keeps the page (and unlocks it). */
int shmem_writeout(struct folio *folio, struct swap_iocb **plug, struct list_head *folio_list)
{
    (void)folio;
    (void)plug;
    (void)folio_list;
    return -ENOSPC;
}

static DECLARE_WAIT_QUEUE_HEAD(folio_unlocked);

void __folio_lock(struct folio *folio)
{
    wait_event(folio_unlocked, folio_trylock(folio));
}

void folio_unlock(struct folio *folio)
{
    clear_bit_unlock(PG_locked, folio_flags(folio, 0));
    wake_up_all(&folio_unlocked);
}

/* Shim pages are never on an LRU list or written back, so accessed, dirty and unevictable marks change nothing. */
void check_move_unevictable_folios(struct folio_batch *batch)
{
    (void)batch;
}

void folio_mark_accessed(struct folio *folio)
{
    (void)folio;
}

bool folio_mark_dirty(struct folio *folio)
{
    (void)folio;
    return false;
}

bool set_page_dirty(struct page *page)
{
    return folio_mark_dirty(page_folio(page));
}

bool folio_clear_dirty_for_io(struct folio *folio)
{
    (void)folio;
    return false;
}

void mark_page_accessed(struct page *page)
{
    folio_mark_accessed(page_folio(page));
}

void __folio_batch_release(struct folio_batch *batch)
{
    for (unsigned int index = 0; index < folio_batch_count(batch); index++)
        folio_put(batch->folios[index]);
    folio_batch_reinit(batch);
}
