/* kernel/vfs/disk_filesystems/fat/cluster_cache.h — per-file cache of contiguous cluster runs for FAT and exFAT, like Linux fat_cache. */
#pragma once
#include <stdint.h>

#define CLUSTER_CACHE_RUNS 8

typedef struct cluster_run {
    uint32_t file_cluster;      /* index of the first cluster of the run within the file */
    uint32_t disk_cluster;
    uint32_t length;
    uint32_t last_use;
} cluster_run_t;

typedef struct cluster_cache {
    cluster_run_t runs[CLUSTER_CACHE_RUNS];
    uint32_t      run_count;
    uint32_t      use_clock;
} cluster_cache_t;

/* The closest known file cluster at or before file_cluster and its disk cluster; returns 0 when nothing fits. */
int  cluster_cache_lookup(cluster_cache_t *cache, uint32_t file_cluster, uint32_t *known_file_cluster, uint32_t *disk_cluster);
/* Records that file cluster file_cluster lives at disk_cluster; neighbours on disk grow one run. */
void cluster_cache_add(cluster_cache_t *cache, uint32_t file_cluster, uint32_t disk_cluster);
/* Forgets every cluster from index cluster_total on, after the chain was cut there. */
void cluster_cache_truncate(cluster_cache_t *cache, uint32_t cluster_total);
