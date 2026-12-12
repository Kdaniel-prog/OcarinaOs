/* linux/scatterlist.h — scatter-gather lists (same encoding of chain/end markers as Linux). */
#pragma once
#include <linux/types.h>
#include <linux/string.h>
#include <linux/bug.h>
#include <linux/mm.h>

struct scatterlist {
    unsigned long page_link;
    unsigned int  offset;
    unsigned int  length;
    dma_addr_t    dma_address;
    unsigned int  dma_length;
};

struct sg_table {
    struct scatterlist *sgl;
    unsigned int nents;
    unsigned int orig_nents;
};

#define SG_CHAIN     0x01UL
#define SG_END       0x02UL
#define SG_PAGE_LINK_MASK (SG_CHAIN | SG_END)

#define sg_dma_address(sg) ((sg)->dma_address)
#define sg_dma_len(sg)     ((sg)->dma_length)

static inline bool sg_is_chain(const struct scatterlist *sg) { return sg->page_link & SG_CHAIN; }
static inline bool sg_is_last(const struct scatterlist *sg) { return sg->page_link & SG_END; }

static inline struct scatterlist *sg_chain_ptr(const struct scatterlist *sg)
{
    return (struct scatterlist *)(sg->page_link & ~SG_PAGE_LINK_MASK);
}

static inline struct page *sg_page(const struct scatterlist *sg)
{
    return (struct page *)(sg->page_link & ~SG_PAGE_LINK_MASK);
}

static inline void sg_assign_page(struct scatterlist *sg, struct page *page)
{
    sg->page_link = (sg->page_link & SG_END) | (unsigned long)page;
}

static inline void sg_set_page(struct scatterlist *sg, struct page *page, unsigned int length, unsigned int offset)
{
    sg_assign_page(sg, page);
    sg->offset = offset;
    sg->length = length;
}

static inline void sg_set_buf(struct scatterlist *sg, const void *buffer, unsigned int length)
{
    sg_set_page(sg, virt_to_page(buffer), length, offset_in_page(buffer));
}

static inline void sg_mark_end(struct scatterlist *sg)
{
    sg->page_link = (sg->page_link | SG_END) & ~SG_CHAIN;
}

static inline void sg_unmark_end(struct scatterlist *sg)
{
    sg->page_link &= ~SG_END;
}

static inline void sg_chain(struct scatterlist *previous, unsigned int previous_count, struct scatterlist *next)
{
    previous[previous_count - 1].offset = 0;
    previous[previous_count - 1].length = 0;
    previous[previous_count - 1].page_link = ((unsigned long)next | SG_CHAIN) & ~SG_END;
}

static inline struct scatterlist *sg_next(struct scatterlist *sg)
{
    if (sg_is_last(sg))
        return NULL;
    sg++;
    if (unlikely(sg_is_chain(sg)))
        sg = sg_chain_ptr(sg);
    return sg;
}

static inline dma_addr_t sg_phys(struct scatterlist *sg)
{
    return page_to_phys(sg_page(sg)) + sg->offset;
}

static inline void *sg_virt(struct scatterlist *sg)
{
    return (char *)page_address(sg_page(sg)) + sg->offset;
}

static inline void sg_init_table(struct scatterlist *table, unsigned int count)
{
    memset(table, 0, sizeof(*table) * count);
    sg_mark_end(&table[count - 1]);
}

static inline void sg_init_one(struct scatterlist *sg, const void *buffer, unsigned int length)
{
    sg_init_table(sg, 1);
    sg_set_buf(sg, buffer, length);
}

#define for_each_sg(list, sg, count, index) \
    for ((index) = 0, (sg) = (list); (index) < (count); (index)++, (sg) = sg_next(sg))
