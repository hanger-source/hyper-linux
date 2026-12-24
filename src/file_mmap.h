/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
#ifndef HL_FILE_MMAP_H
#define HL_FILE_MMAP_H

#include "guest.h"
#include <stdint.h>

/* Stage-2 IPA space reserved for MAP_SHARED views below the SysV band. */
#define HL_FILE_MAP_BYTES 0x80000000ULL
typedef struct {
    uint64_t va, length, offset, ipa, map_size;
    int writable;
} hl_file_map_record_t;

typedef struct hl_file_map {
    struct hl_file_map *next;
    hl_file_map_record_t record;
    void *host;
    int fd;
    /* One byte per Linux page; partial munmap need not retain a live alias. */
    unsigned char *live;
} hl_file_map_t;

int64_t hl_file_mmap(guest_t *g, uint64_t va, uint64_t length,
                     int prot, int fd, uint64_t offset, int anonymous);
int hl_file_munmap(guest_t *g, uint64_t start, uint64_t end);
int hl_file_mprotect(guest_t *g, uint64_t start, uint64_t end, int prot);
int64_t hl_file_msync(guest_t *g, uint64_t start, uint64_t length, int flags);
void *hl_file_mmap_resolve(const guest_t *g, uint64_t va, uint64_t *avail);
void hl_file_mmap_clear(guest_t *g);
/* Consumes fd on both success and failure. Page tables arrive via fork IPC. */
int hl_file_mmap_import(guest_t *g, const hl_file_map_record_t *record,
                        int fd, const unsigned char *live);
/* Hold while serializing the file_maps list and its owned descriptors. */
void hl_file_mmap_lock(void);
void hl_file_mmap_unlock(void);
/* Retain HVF's backing handle before a guest unlinks a read-only file.
 * Export sets *copy to an owned duplicate or -1 when no backing exists.
 * Duplication errors fail the operation. Attach consumes fd on every path. */
void hl_file_mmap_prepare_fd(int fd);
int hl_file_mmap_export_fd(int fd, int *copy);
int hl_file_mmap_attach_fd(int fd, int backing);
#endif
