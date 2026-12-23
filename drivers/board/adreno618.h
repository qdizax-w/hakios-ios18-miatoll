/*
 * The Adreno 618 kept on (adreno618.c, boot-arg a618=8), as board/adreno.c's darwin_gpu_*() need it: while a618_kept is
 * true, and once it has been, each of those hands its call to the one of the same name here.
 */
#ifndef _DARWIN_ADRENO618_H
#define _DARWIN_ADRENO618_H

#include <stdbool.h>
#include <stdint.h>

extern bool a618_kept;          /* it is on, and takes work */
extern bool a618_ours;          /* it has been: this board's GPU is this one */
bool a618_gpu_parameter(uint32_t which, uint64_t *value);
bool a618_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void a618_gpu_mapped(void);
bool a618_gpu_unmap(uint64_t address, uint64_t size);
uint32_t a618_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
bool a618_gpu_done(uint32_t fence);
uint32_t a618_gpu_last(void);
uint32_t a618_gpu_reached(void);
uint32_t a618_gpu_took(uint32_t fence);
void a618_gpu_report(const char *why);
void a618_gpu_ib(uint64_t ib[2]);
uint32_t a618_gpu_mhz(void);
void a618_gpu_stop(void);
void a618_gpu_quiesce(void);

#endif /* _DARWIN_ADRENO618_H */
