/* kernel/vfs/disk_filesystems/fat/cluster_cache.c — cluster run cache shared by FAT and exFAT; see docs/kernel/filesystems.md. */
#include "cluster_cache.h"
#include <stddef.h>

int cluster_cache_lookup(cluster_cache_t *cache, uint32_t file_cluster, uint32_t *known_file_cluster, uint32_t *disk_cluster) {
    cluster_run_t *best = NULL;
    uint32_t best_offset = 0;
    for (uint32_t index = 0; index < cache->run_count; index++) {
        cluster_run_t *run = &cache->runs[index];
        if (run->file_cluster > file_cluster) continue;
        uint32_t offset = file_cluster - run->file_cluster;
        if (offset >= run->length) offset = run->length - 1;
        if (!best || run->file_cluster + offset > best->file_cluster + best_offset) { best = run; best_offset = offset; }
    }
    if (!best) return 0;
    best->last_use = ++cache->use_clock;
    *known_file_cluster = best->file_cluster + best_offset;
    *disk_cluster = best->disk_cluster + best_offset;
    return 1;
}

void cluster_cache_add(cluster_cache_t *cache, uint32_t file_cluster, uint32_t disk_cluster) {
    cluster_run_t *oldest = &cache->runs[0];
    for (uint32_t index = 0; index < cache->run_count; index++) {
        cluster_run_t *run = &cache->runs[index];
        if (file_cluster >= run->file_cluster && file_cluster - run->file_cluster < run->length) return;
        if (run->file_cluster + run->length == file_cluster && run->disk_cluster + run->length == disk_cluster) {
            run->length++;
            run->last_use = ++cache->use_clock;
            return;
        }
        if (run->last_use < oldest->last_use) oldest = run;
    }
    cluster_run_t *slot = cache->run_count < CLUSTER_CACHE_RUNS ? &cache->runs[cache->run_count++] : oldest;
    *slot = (cluster_run_t){ file_cluster, disk_cluster, 1, ++cache->use_clock };
}

void cluster_cache_truncate(cluster_cache_t *cache, uint32_t cluster_total) {
    for (uint32_t index = 0; index < cache->run_count;) {
        cluster_run_t *run = &cache->runs[index];
        if (run->file_cluster >= cluster_total) { *run = cache->runs[--cache->run_count]; continue; }
        if (cluster_total - run->file_cluster < run->length) run->length = cluster_total - run->file_cluster;
        index++;
    }
}
