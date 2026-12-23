/*
 * The Adreno 618 of the SM7125 (miatoll): powered, its GMU booted, its shader loaded through TrustZone and its command
 * processor started. board/adreno.c is the A660 family's, whose GMU speaks another protocol. Off unless asked for:
 *
 *   a618=1  read only: the clocks and power switches; the GMU's registers if it has power
 *   a618=2  ... the CX half's power and the GMU's clocks on, the SMMU looked at, the GMU's memories tried
 *   a618=3  ... the GMU's firmware (fw/a618_gmu.bin) started, and held in reset again
 *   a618=4  ... the GMU behind the SMMU, its queues, the version 1 protocol: levels, bandwidth, test
 *   a618=5  ... the GX half and the shader cores' power on; the first registers of the 3D core; and off again
 *   a618=6  ... the signed zap shader (fw/a615_zap.*) through TrustZone
 *   a618=7  ... the command processor (fw/a630_sqe.fw): a ring, out of secure mode, a word and a fence written to memory
 *
 *   a618=8  ... and the GPU stays on for the system to draw with: the service DarwinGPU (iokit/Kernel/BoardGPU.cpp), whose
 *           darwin_gpu_*() board/adreno.c hands to a618_gpu_*() below. a618_level=N is its speed (1 the lowest)
 *   a618=100      nothing but the notes of a run before that hung the phone (NOTES_PA below)
 *   a618_slow=MS  waits before each step the bus could hang on (less than WDT_SECONDS)
 *
 * Each stage stops at its first failure. The firmware is the phone's own (/vendor/firmware), in the small image's fw/.
 *
 * From Bergamota's Adreno 630 bring-up (patches-12377/0103, bergamota_a630.c and bergamota_a630_pas.c), which has the
 * same steps for the SDM845; this file is that one with the 618's values. Its notice:
 *
 *   MIT License. Copyright (c) 2026 Moizes Sousa and the Bergamota contributors
 *   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 *   documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 *   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to the following conditions: The above copyright
 *   notice and this permission notice shall be included in all copies or substantial portions of the Software. THE
 *   SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 *   WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS
 *   OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 *   OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * What differs from the 630, and where it is from: the phone's device tree (kgsl-3d0@5000000, gmu@506a000,
 * smmu-kgsl@5040000, gpu_region@93b15000) and, for numbers only, Linux's gpucc-sc7180.c, gcc-sc7180.c, a6xx_gmu.c,
 * a6xx_hfi.c, a6xx_gpu.c and sc7180.dtsi. Register numbers are word indexes, as in a6xx.xml.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern_xnu.h>

#include "adreno618.h"
#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "miatoll.h"
#include "scm.h"

extern boolean_t pmap_valid_page(ppnum_t pn);

/*
 * A register nobody answers for stops the whole SoC, the loader and its log with it. So what this driver says is kept
 * as well in memory that a restart leaves alone -- the middle of the second crash record of dt: ramoops@9d800000, which
 * Android's kernel writes only if it crashes twice -- and the next run says it; and the SoC's own watchdog
 * (dt: qcom,wdt@17c10000, on its 32 kHz clock) restarts the phone when no line has been said for WDT_SECONDS.
 */
#define NOTES_PA        0x9d8c0000ull
#define NOTES_SIZE      0x10000u
#define NOTES_MAGIC     0x38313661u             /* "a618" */
#define WDT_PA          0x17c10000
#define WDT_RST         0x04
#define WDT_EN          0x08
#define WDT_BARK        0x10
#define WDT_BITE        0x14
#define WDT_SECONDS     12u

static volatile uint32_t *notes;                /* magic, length, then the text */
static vm_offset_t wdt;

static void
wdt_write(uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)(wdt + reg) = value;
	darwin_barrier();
}

static void __printflike(1, 2)
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (notes != NULL) {
		volatile char *text = (volatile char *)(notes + 2);
		uint32_t at = notes[1];

		for (const char *c = line; *c != 0 && at < NOTES_SIZE - 8; c++) {
			text[at++] = *c;
		}
		darwin_barrier();
		notes[1] = at;
		darwin_barrier();
	}
	if (wdt != 0) {
		wdt_write(WDT_RST, 1);
	}
	darwin_say("%s", line);
}

/* What the run before this one said last, if it was not given back in order; then the notes are this run's. */
static void
notes_open(void)
{
	volatile uint32_t *kept;
	uint32_t length;

	if (pmap_valid_page((ppnum_t)(NOTES_PA >> PAGE_SHIFT))) {
		darwin_say("a618: the place of the notes is memory this kernel uses: none are kept\n");
		return;
	}
	if ((kept = (volatile uint32_t *)ml_io_map_wcomb(NOTES_PA, NOTES_SIZE)) == NULL) {
		return;
	}
	length = kept[1];
	if (kept[0] == NOTES_MAGIC && length != 0 && length <= NOTES_SIZE - 8) {
		volatile char *text = (volatile char *)(kept + 2);
		char line[200];
		uint32_t n = 0;

		darwin_say("a618: before: a run did not end; what it said:\n");
		for (uint32_t i = 0; i < length; i++) {
			if (text[i] != '\n') {
				line[n++] = text[i];
			}
			if (text[i] == '\n' || n == sizeof(line) - 1 || i + 1 == length) {
				line[n] = 0;
				darwin_say("a618: before: %s\n", line);
				n = 0;
			}
		}
	} else {
		darwin_say("a618: before: no notes of an earlier run (%#x, %u)\n", kept[0], length);
	}
	kept[1] = 0;
	kept[0] = NOTES_MAGIC;
	darwin_barrier();
	notes = kept;
}

static void
wdt_on(void)
{
	if ((wdt = ml_io_map(WDT_PA, 0x1000)) == 0) {
		return;
	}
	wdt_write(WDT_EN, 0);
	wdt_write(WDT_RST, 1);
	wdt_write(WDT_BARK, WDT_SECONDS * 32765);
	wdt_write(WDT_BITE, WDT_SECONDS * 32765);
	wdt_write(WDT_EN, 1);
	say("a618: the watchdog is on (%#x), %u s\n", *(volatile uint32_t *)(wdt + WDT_EN), WDT_SECONDS);
}

static void
wdt_off_and_notes_closed(void)
{
	if (wdt != 0) {
		wdt_write(WDT_EN, 0);
		wdt = 0;
	}
	if (notes != NULL) {
		notes[1] = 0;
		darwin_barrier();
		notes = NULL;
	}
}

#define printf say

extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static bool zap_load(void);
static bool zap_shutdown(void);
static bool zap_running(void);

static void
dma_sync(const void *start, vm_size_t size)
{
	darwin_cache_flush((uintptr_t)start, (uintptr_t)start + size);
	darwin_barrier();
}

/* ------------------------------------------------------------------ */
/* Register map                                                        */
/* ------------------------------------------------------------------ */

#define GCC_PA                  0x00100000
#define GCC_SIZE                0x00090000
#define GCC_GPU_CFG_AHB_CBCR    0x71004         /* gcc-sc7180.c */
#define GCC_GPU_MEMNOC_GFX_CBCR 0x7100c         /* GMU "memnoc" clock, BRANCH_VOTED */
#define GCC_GPU_SNOC_DVM_CBCR   0x71018
#define GCC_DDRSS_GPU_AXI_CBCR  0x4452c         /* GMU "axi" clock */
#define GCC_GPU_GPLL0_VOTE      0x52000
#define GCC_GPU_GPLL0           (1u << 15)
#define GCC_GPU_GPLL0_DIV       (1u << 16)      /* parent of the 200 MHz GMU source */
#define CBCR_CLK_ENABLE         (1u << 0)
#define CBCR_CLK_OFF            (1u << 31)

#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_HW_CONTROL         (1u << 1)
#define GDSC_CLK_DIS_WAIT_MASK  (0xfu << 12)
#define GDSC_CLK_DIS_WAIT(v)    ((uint32_t)(v) << 12)
#define GDSC_PWR_ON             (1u << 31)
#define GDSC_TIMEOUT_US         500

#define GPUCC_PA                0x05090000      /* gpucc-sc7180.c, dt: qcom,gpucc@5090000 */
#define GPUCC_SIZE              0x00009000
#define GPUCC_GX_GDSCR          0x100c
#define GPUCC_CX_GDSCR          0x106c
#define GPUCC_CX_GDS_HW_CTRL    0x1540          /* gds_hw_ctrl: CX status */
#define GPUCC_GMU_CMD_RCGR      0x1120
#define GPUCC_GMU_CFG_RCGR      0x1124
#define GPUCC_CX_GMU_CBCR       0x1098
#define CX_GMU_CBCR_WAKE_SLEEP  ((0xfu << 8) | (0xfu << 4))     /* gpu_cc_sc7180_probe */
#define RCG_CMD_UPDATE          (1u << 0)
/* 200 MHz = GPLL0_OUT_MAIN_DIV (parent_map source 6) / 1.5: SRC_SEL [10:8] = 6, SRC_DIV [4:0] = 2 */
#define GMU_RCG_CFG_200MHZ      ((6u << 8) | 2u)

static const struct {
	const char *name;
	uint32_t    off;
} gpucc_cbcr[] = {
	{ "ahb", 0x1078 },
	{ "cx_gmu", 0x1098 },
	{ "cxo", 0x109c },
	{ "cx_snoc_dvm", 0x108c },
	{ "cx_apb", 0x1088 },
	{ "cxo_aon", 0x1004 },
	{ "gx_gfx3d", 0x1054 },
	{ "gx_gmu", 0x1064 },
	{ "gx_cxo", 0x1060 },
	{ "crc_ahb", 0x107c },
};
enum { CC_AHB, CC_CX_GMU, CC_CXO, CC_CX_SNOC_DVM, CC_CX_APB, CC_CXO_AON, CC_GX_GFX3D, CC_GX_GMU, CC_GX_CXO, CC_CRC_AHB };
#define CC_N                    (sizeof(gpucc_cbcr) / sizeof(gpucc_cbcr[0]))

/* GPU core: 0x05000000, register N at byte N * 4. GMU: 0x0506a000, same scheme. */
#define GPU_PA                  0x05000000
#define GPU_SIZE                0x00040000
#define GMU_PA                  0x0506a000
#define GMU_SIZE                0x00031000
#define R(r)                    ((uint32_t)(r) * 4u)

/* GMU registers (dword indexes from the GMU base, a6xx_gmu.xml.h). */
#define GMU_CM3_ITCM            R(0x0c00)
#define GMU_CM3_DTCM            R(0x1c00)
#define GMU_TCM_SIZE            0x4000
#define GMU_ICACHE_CONFIG       R(0x4c00)
#define GMU_DCACHE_CONFIG       R(0x4c01)
#define GMU_SYS_BUS_CONFIG      R(0x4c0f)
#define GMU_CM3_SYSRESET        R(0x5000)
#define GMU_CM3_BOOT_CONFIG     R(0x5001)
#define GMU_CX_GMU_WFI_CONFIG   R(0x5002)       /* downstream a6xx_gmu_start; not in Linux */
#define GMU_CM3_FW_INIT_RESULT  R(0x501c)
#define GMU_CM3_CFG             R(0x502d)
#define GMU_POWER_COUNTER_EN    R(0x5040)
#define GMU_PWR_COL_INTER_FRAME_CTRL R(0x50c0)
#define GMU_SPTPRAC_PWR_CLK_STATUS R(0x50d0)
#define GMU_RPMH_CTRL           R(0x50e8)
#define GMU_PWR_COL_KEEPALIVE   R(0x50c3)       /* 1: the GMU does not take GX's power away */
#define GMU_DCVS_ACK_OPTION     R(0x23fc)       /* in the GMU's memory, as the three before them */
#define GMU_DCVS_PERF_SETTING   R(0x23fd)
#define GMU_DCVS_BW_SETTING     R(0x23fe)
#define GMU_DCVS_RETURN         R(0x23ff)
#define GMU_RPMH_POWER_STATE    R(0x50ec)
#define GMU_PWR_COL_CP_MSG      R(0x5100)
#define GMU_PWR_COL_CP_RESP     R(0x5101)
#define GMU_HFI_CTRL_STATUS     R(0x5180)
#define GMU_HFI_VERSION_INFO    R(0x5181)
#define GMU_HFI_SFR_ADDR        R(0x5182)
#define GMU_HFI_QTBL_INFO       R(0x5184)
#define GMU_HFI_QTBL_ADDR       R(0x5185)
#define GMU_HFI_CTRL_INIT       R(0x5186)
#define GMU_GMU2HOST_INTR_CLR   R(0x5191)
#define GMU_GMU2HOST_INTR_INFO  R(0x5192)
#define GMU_HOST2GMU_INTR_SET   R(0x5194)
#define GMU_GENERAL_7           R(0x51cc)
#define GMU_BOOT_SLUMBER_OPTION R(0x23f8)       /* in the GMU DTCM */
#define GMU_GX_VOTE_IDX         R(0x23f9)
#define GMU_MX_VOTE_IDX         R(0x23fa)
#define GMU_GX_SPTPRAC_CLOCK_CONTROL R(0x0080)
#define GMU_GX_SPTPRAC_POWER_CONTROL R(0x0081)
#define GMU_AO_HOST_INTERRUPT_STATUS R(0x9305)
#define GMU_RSCC_CONTROL_REQ    R(0x9307)
#define GMU_RSCC_CONTROL_ACK    R(0x9308)
#define GMU_AO_AHB_FENCE_CTRL   R(0x9310)
#define GMU_AHB_FENCE_RANGE_0   R(0x9311)
#define GMU_AHB_FENCE_RANGE_1   R(0x9312)
#define GMU_AHB_FENCE_STATUS    R(0x9313)
/* RSCC block: GMU base + 0x23000 (a6xx_gmu_init), register N at byte N * 4. */
#define RSCC(r)                 (0x23000u + R(r))
#define RSCC_RSC_STATUS0_DRV0   0x0004
#define RSCC_PDC_SEQ_START_ADDR 0x0008
#define RSCC_PDC_MATCH_VALUE_LO 0x0009
#define RSCC_PDC_MATCH_VALUE_HI 0x000a
#define RSCC_PDC_SLAVE_ID_DRV0  0x000b
#define RSCC_HIDDEN_TCS_CMD0_ADDR 0x000d
#define RSCC_HIDDEN_TCS_CMD0_DATA 0x000e
#define RSCC_OVERRIDE_START_ADDR 0x0100
#define RSCC_SEQ_BUSY_DRV0      0x0101
#define RSCC_SEQ_MEM_0_DRV0     0x0180
#define RSCC_TCS0_DRV0_STATUS   0x0346
#define RSC_CMD_OFFSET          2

/* GPU PDC blocks: dt: kgsl_gmu_pdc_cfg, kgsl_gmu_pdc_seq. */
#define PDC_CFG_PA              0x0b290000
#define PDC_SEQ_PA              0x0b490000
#define PDC_SIZE                0x00010000
#define PDC_GPU_ENABLE_PDC      0x1140
#define PDC_GPU_SEQ_START_ADDR  0x1148
#define PDC_GPU_TCS1_CONTROL    0x1572
#define PDC_GPU_TCS1_CMD_ENABLE_BANK 0x1573
#define PDC_GPU_TCS1_CMD_WAIT_FOR_CMPL_BANK 0x1574
#define PDC_GPU_TCS1_CMD0_MSGID 0x1575
#define PDC_GPU_TCS3_CONTROL    0x15d6
#define PDC_GPU_TCS3_CMD_ENABLE_BANK 0x15d7
#define PDC_GPU_TCS3_CMD_WAIT_FOR_CMPL_BANK 0x15d8
#define PDC_GPU_TCS3_CMD0_MSGID 0x15d9
#define PDC_CMD_OFFSET          4
#define PDC_ENABLE_REG_VALUE    0x80000001u

/* GPU core registers (a6xx.xml.h). */
#define A6XX_RBBM_VBIF_CLIENT_QOS_CNTL 0x0010
#define A6XX_RBBM_INTERFACE_HANG_INT_CNTL 0x001f
#define A6XX_RBBM_INT_0_STATUS  0x0201
#define A6XX_RBBM_STATUS        0x0210
#define A6XX_RBBM_INT_CLEAR_CMD 0x0037
#define A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED 0x050b
#define A6XX_CP_RB_BASE         0x0800
#define A6XX_CP_RB_CNTL         0x0802
#define A6XX_CP_RB_RPTR_ADDR    0x0804
#define A6XX_CP_RB_RPTR         0x0806
#define A6XX_CP_RB_WPTR         0x0807
#define A6XX_CP_SQE_CNTL        0x0808
#define A6XX_CP_HW_FAULT        0x0821
#define A6XX_CP_INTERRUPT_STATUS 0x0823
#define A6XX_CP_PROTECT_STATUS  0x0824
#define A6XX_CP_STATUS_1        0x0825
#define A6XX_CP_ADDR_MODE_CNTL  0x0842
#define A6XX_CP_SQE_INSTR_BASE  0x0830
#define A6XX_CP_ROQ_THRESHOLDS_1 0x08c1
#define A6XX_CP_ROQ_THRESHOLDS_2 0x08c2
#define A6XX_CP_MEM_POOL_SIZE   0x08c3
#define A6XX_CP_AHB_CNTL        0x098d
#define A6XX_CP_ALWAYS_ON_COUNTER 0x0980
#define A6XX_UCHE_ADDR_MODE_CNTL 0x0e00
#define A6XX_UCHE_WRITE_RANGE_MAX 0x0e05
#define A6XX_UCHE_WRITE_THRU_BASE 0x0e07
#define A6XX_UCHE_TRAP_BASE     0x0e09
#define A6XX_UCHE_GMEM_RANGE_MIN 0x0e0b
#define A6XX_UCHE_GMEM_RANGE_MAX 0x0e0d
#define A6XX_UCHE_CACHE_WAYS    0x0e17
#define A6XX_UCHE_FILTER_CNTL   0x0e18
#define A6XX_UCHE_CLIENT_PF     0x0e19
#define A6XX_VSC_ADDR_MODE_CNTL 0x0c01
#define A6XX_GRAS_ADDR_MODE_CNTL 0x8601
#define A6XX_RB_ADDR_MODE_CNTL  0x8e05
#define A6XX_PC_DBG_ECO_CNTL    0x9e00
#define A6XX_PC_ADDR_MODE_CNTL  0x9e01
#define A6XX_VPC_ADDR_MODE_CNTL 0x9601
#define A6XX_VFD_ADDR_MODE_CNTL 0xa601
#define A6XX_SP_ADDR_MODE_CNTL  0xae01
#define A6XX_TPL1_ADDR_MODE_CNTL 0xb601
#define A6XX_HLSQ_ADDR_MODE_CNTL 0xbe05
#define A6XX_GBIF_HALT          0x3c45
#define A6XX_RBBM_GBIF_HALT     0x0016
#define A618_GMU_CHIPID         0x06018000u     /* chip id 0x06010800, minor and patch packed as the GMU wants */

/* ------------------------------------------------------------------ */
/* Global state and helpers                                            */
/* ------------------------------------------------------------------ */

static vm_offset_t gcc, cc, gmu, gpu_regs, smmu_base;
static int a618_mode;
static int a618_slow;           /* a618_slow=MS: waited before each step that a bus could hang on */

/* What comes next, said before it is done: after a hang the last of these lines names the culprit. */
static void __printflike(1, 2)
next(const char *format, ...)
{
	char line[160];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("a618: next: %s\n", line);
	if (a618_slow > 0) {
		delay_for_interval((uint32_t)a618_slow, NSEC_PER_MSEC);
	}
}

static uint32_t
gpu_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
gpu_wr(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile ("dsb osh" ::: "memory");
}

/* Poll until (reg & mask) == want; true on success. */
static bool
gpu_poll(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned us)
{
	for (unsigned i = 0; i <= us; i++) {
		if ((gpu_rd(base, off) & mask) == want) {
			return true;
		}
		delay(1);
	}
	return false;
}

/* GPU core register N (dword index). Only valid with GX on and OOB_GPU held. */
static uint32_t
gpu_r(uint32_t reg)
{
	return gpu_rd(gpu_regs, R(reg));
}

static void
gpu_w(uint32_t reg, uint32_t value)
{
	gpu_wr(gpu_regs, R(reg), value);
}

static void
gpu_w64(uint32_t reg, uint64_t value)
{
	gpu_w(reg, (uint32_t)value);
	gpu_w(reg + 1, (uint32_t)(value >> 32));
}

/*
 * A physically contiguous block, out of the caches and seen here through a mapping of its own without them (as
 * adreno.c's block_uncached()), so that the SMMU's walker, the GMU, the command processor and this processor see the
 * same bytes. The cached mapping is not touched after this.
 */
static bool
dma_alloc(vm_size_t size, vm_offset_t *va, uint64_t *pa)
{
	vm_offset_t kva;
	uint64_t phys;

	size = round_page(size);
	if (kmem_alloc_contig(kernel_map, &kva, size, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("a618: no contiguous memory (%lu bytes)\n", (unsigned long)size);
		return false;
	}
	phys = kvtophys(kva);
	for (vm_size_t i = 0; i < size; i += PAGE_SIZE) {
		if (phys == 0 || kvtophys(kva + i) != phys + i) {
			printf("a618: the block is not physically contiguous\n");
			return false;
		}
	}
	dma_sync((const void *)kva, size);
	*va = ml_io_map_wcomb(phys, size);
	*pa = phys;
	return *va != 0;
}

/* A file of the small image's fw/, or NULL. It stays where it is: nothing to give back. */
static const uint8_t *
fw_get(const char *file, size_t *len)
{
	uint64_t size = 0;
	const uint8_t *data = darwin_image_file("fw", file, &size, NULL);

	*len = (size_t)size;
	return data;
}

/* ------------------------------------------------------------------ */
/* cmd-db (read-only): ARC level tables for the DCVS votes             */
/* ------------------------------------------------------------------ */

#define CMDDB_PA        0x80820000u     /* where dt: qcom,cmd-db@c3f000c points */
#define CMDDB_SIZE      0x00020000u
#define CMDDB_MAGIC     0x0c0330dbu
#define CMDDB_HEADER    144u
#define CMDDB_ENTRY     24u
#define CMDDB_SLAVE_ARC 3u
#define CMDDB_SLAVE_BCM 5u

static vm_offset_t cmddb;

static uint32_t
db_rd(uint32_t off)
{
	return gpu_rd(cmddb, off & ~3u);
}

static uint16_t
db16(uint32_t off)
{
	return (uint16_t)(db_rd(off) >> (8u * (off & 3u)));
}

static bool
db_range(uint32_t off, uint32_t size)
{
	return off <= CMDDB_SIZE && size <= CMDDB_SIZE - off;
}

static bool
cmddb_map(void)
{
	if (!cmddb) {
		cmddb = ml_io_map_wcomb(CMDDB_PA, CMDDB_SIZE);  /* memory, not registers */
	}
	if (!cmddb) {
		printf("a618: cmd-db map failed\n");
		return false;
	}
	if (db_rd(4) != CMDDB_MAGIC || db_rd(0) != 1 || (db_rd(140) & 1u)) {
		printf("a618: cmd-db at %#x: version %#x magic %#x flags %#x not usable\n",
		    CMDDB_PA, db_rd(0), db_rd(4), db_rd(140));
		return false;
	}
	return true;
}

/*
 * Find resource res (up to 8 chars). Returns its slave type (3 ARC, 4 VRM, 5 BCM)
 * or -1, and the address; for ARC resources the u16 aux table is copied into
 * vals[max] and *num counts levels the way KGSL's rpmh_arc_cmds does.
 */
static int
cmddb_lookup(const char *res, uint32_t *address, uint16_t *vals, unsigned max, unsigned *num)
{
	uint32_t key[2] = { 0, 0 };
	unsigned matches = 0, len = 0, kind = 0;

	if (!cmddb_map()) {
		return -1;
	}
	for (unsigned i = 0; i < 8 && res[i]; i++) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	for (unsigned i = 0; i < 8; i++) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = CMDDB_HEADER + db16(h + 2);
		uint32_t aux = CMDDB_HEADER + db16(h + 4);
		unsigned count = db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) || !db_range(entries, count * CMDDB_ENTRY) ||
		    !db_range(aux, 0)) {
			printf("a618: cmd-db: malformed slave header %u\n", i);
			return -1;
		}
		for (unsigned j = 0; j < count; j++) {
			uint32_t e = entries + CMDDB_ENTRY * j;
			if (db_rd(e) != key[0] || db_rd(e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = db_rd(e + 16), off = aux + db16(e + 22);
			len = db16(e + 20);
			if (!db_range(off, len)) {
				return -1;
			}
			if (slave == CMDDB_SLAVE_ARC && vals) {
				for (unsigned k = 0; k < max; k++) {
					vals[k] = k < len / 2 ? db16(off + 2 * k) : 0;
				}
			}
			*address = addr;
			kind = slave;
			matches++;
		}
	}
	if (matches != 1) {
		return -1;
	}
	if (kind == CMDDB_SLAVE_ARC && vals && num) {
		for (*num = 1; *num < MIN(len / 2, max); ++*num) {
			if (vals[*num - 1] != 0 && vals[*num] == 0) {
				break;
			}
		}
	}
	return (int)kind;
}

/* ------------------------------------------------------------------ */
/* Stage 1/2: read-only report, CX GDSC and GMU clocks                 */
/* ------------------------------------------------------------------ */

/* Returns true when the CX domain and the GMU clocks are up. */
static bool
gpu_report(uint32_t *gx_gdscr)
{
	uint32_t cfg_ahb, cx_gdscr, cbcr[CC_N];

	next("read GCC");
	cfg_ahb = gpu_rd(gcc, GCC_GPU_CFG_AHB_CBCR);
	printf("a618: GCC cfg_ahb 0x%08x memnoc_gfx 0x%08x snoc_dvm_gfx 0x%08x ddrss_gpu_axi 0x%08x gpll0 vote 0x%08x\n",
	    cfg_ahb, gpu_rd(gcc, GCC_GPU_MEMNOC_GFX_CBCR), gpu_rd(gcc, GCC_GPU_SNOC_DVM_CBCR),
	    gpu_rd(gcc, GCC_DDRSS_GPU_AXI_CBCR), gpu_rd(gcc, GCC_GPU_GPLL0_VOTE));
	*gx_gdscr = 0;
	if (cfg_ahb & CBCR_CLK_OFF) {
		printf("a618: GPU CC config clock off; GPU CC not read\n");
		return false;
	}
	next("read the GPU clock controller");
	cx_gdscr = gpu_rd(cc, GPUCC_CX_GDSCR);
	*gx_gdscr = gpu_rd(cc, GPUCC_GX_GDSCR);
	printf("a618: GDSC cx 0x%08x (%s, hw status 0x%08x) gx 0x%08x (%s)\n",
	    cx_gdscr, (cx_gdscr & GDSC_PWR_ON) ? "on" : "off", gpu_rd(cc, GPUCC_CX_GDS_HW_CTRL),
	    *gx_gdscr, (*gx_gdscr & GDSC_PWR_ON) ? "on" : "off");
	printf("a618: GMU RCG cmd 0x%08x cfg 0x%08x\n",
	    gpu_rd(cc, GPUCC_GMU_CMD_RCGR), gpu_rd(cc, GPUCC_GMU_CFG_RCGR));
	for (unsigned i = 0; i < CC_N; i++) {
		cbcr[i] = gpu_rd(cc, gpucc_cbcr[i].off);
		printf("a618: clk %-12s CBCR 0x%08x (%s)\n", gpucc_cbcr[i].name, cbcr[i],
		    (cbcr[i] & CBCR_CLK_OFF) ? "off" : "on");
	}
	/* GMU registers need the CX GDSC and the GMU, AHB and XO clocks. */
	return (cx_gdscr & GDSC_PWR_ON) && !(cbcr[CC_AHB] & CBCR_CLK_OFF) &&
	       !(cbcr[CC_CX_GMU] & CBCR_CLK_OFF) && !(cbcr[CC_CXO] & CBCR_CLK_OFF);
}

static bool
gpu_map_gmu(void)
{
	if (gmu == 0 && (gmu = ml_io_map(GMU_PA, GMU_SIZE)) == 0) {
		printf("a618: GMU map failed\n");
		return false;
	}
	return true;
}

/* GX domain on and its core clock running: the only time the GPU core may be read. */
static bool
gx_is_on(uint32_t gx_gdscr)
{
	return (gx_gdscr & GDSC_PWR_ON) && !(gpu_rd(cc, gpucc_cbcr[CC_GX_GFX3D].off) & CBCR_CLK_OFF);
}

static void
gpu_report_gmu(uint32_t gx_gdscr)
{
	static const struct {
		const char *name;
		uint32_t    off;
	} regs[] = {
		{ "CM3_SYSRESET", GMU_CM3_SYSRESET }, { "CM3_FW_INIT_RESULT", GMU_CM3_FW_INIT_RESULT },
		{ "CM3_CFG", GMU_CM3_CFG }, { "SPTPRAC_PWR_CLK_STATUS", GMU_SPTPRAC_PWR_CLK_STATUS },
		{ "RPMH_POWER_STATE", GMU_RPMH_POWER_STATE }, { "HFI_CTRL_STATUS", GMU_HFI_CTRL_STATUS },
		{ "GENERAL_7", GMU_GENERAL_7 }, { "RSCC_TCS0_DRV0_STATUS", RSCC(RSCC_TCS0_DRV0_STATUS) },
		{ "RSCC_CONTROL_ACK", GMU_RSCC_CONTROL_ACK }, { "AO_AHB_FENCE_CTRL", GMU_AO_AHB_FENCE_CTRL },
	};

	if (!gpu_map_gmu()) {
		return;
	}
	for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		next("read the GMU's %s", regs[i].name);
		printf("a618: GMU %-24s 0x%08x\n", regs[i].name, gpu_rd(gmu, regs[i].off));
	}
	/* The GPU core is in the GX domain, which the GMU normally controls. */
	if (!gx_is_on(gx_gdscr)) {
		printf("a618: GX domain off; GPU core not read\n");
		return;
	}
	if (!gpu_regs && !(gpu_regs = ml_io_map(GPU_PA, GPU_SIZE))) {
		return;
	}
	next("read the 3D core");
	printf("a618: RBBM_STATUS 0x%08x CP_SQE_INSTR_BASE 0x%08x CP_ALWAYS_ON 0x%08x\n",
	    gpu_r(A6XX_RBBM_STATUS), gpu_r(A6XX_CP_SQE_INSTR_BASE), gpu_r(A6XX_CP_ALWAYS_ON_COUNTER));
}

static bool
gpu_branch_on(vm_offset_t base, uint32_t off, const char *name)
{
	next("clock %s on", name);
	gpu_wr(base, off, gpu_rd(base, off) | CBCR_CLK_ENABLE);
	bool ok = gpu_poll(base, off, CBCR_CLK_OFF, 0, 200);
	printf("a618: enable %-12s CBCR 0x%08x%s\n", name, gpu_rd(base, off),
	    ok ? "" : " (still off after 200 us)");
	return ok;
}

/*
 * CX domain + GMU clocks in the order of Linux a6xx_gmu_resume: CX GDSC (the
 * gpucc power domain), gmu_clk at 200 MHz, then cxo/gmu/axi/memnoc clocks. The
 * GX domain stays with the GMU. The CX rail itself is already voted by the
 * CPUs, UFS and USB (LOW_SVS), so no RPMh vote is made here.
 */
static bool
gpu_power_cx(void)
{
	uint32_t v = gpu_rd(cc, GPUCC_CX_GDSCR);

	if (v & GDSC_HW_CONTROL) {
		printf("a618: CX GDSC under HW control (0x%08x); not touched\n", v);
		return false;
	}
	if (!(v & GDSC_PWR_ON)) {
		next("the CX half's power on");
		v = (v & ~GDSC_CLK_DIS_WAIT_MASK) | GDSC_CLK_DIS_WAIT(8);
		gpu_wr(cc, GPUCC_CX_GDSCR, v);
		gpu_wr(cc, GPUCC_CX_GDSCR, v & ~GDSC_SW_COLLAPSE);
		delay(1);       /* 8 XO cycles before the status bit is valid */
		if (!gpu_poll(cc, GPUCC_CX_GDS_HW_CTRL, GDSC_PWR_ON, GDSC_PWR_ON, GDSC_TIMEOUT_US) &&
		    !gpu_poll(cc, GPUCC_CX_GDS_HW_CTRL, GDSC_PWR_ON, GDSC_PWR_ON, GDSC_TIMEOUT_US)) {
			printf("a618: CX GDSC enable timed out: gdscr 0x%08x hw status 0x%08x\n",
			    gpu_rd(cc, GPUCC_CX_GDSCR), gpu_rd(cc, GPUCC_CX_GDS_HW_CTRL));
			return false;
		}
	}
	printf("a618: CX GDSC on: gdscr 0x%08x hw status 0x%08x\n",
	    gpu_rd(cc, GPUCC_CX_GDSCR), gpu_rd(cc, GPUCC_CX_GDS_HW_CTRL));

	next("GPLL0 for the GPU, and the GMU's clock at 200 MHz");
	gpu_wr(gcc, GCC_GPU_GPLL0_VOTE, gpu_rd(gcc, GCC_GPU_GPLL0_VOTE) | GCC_GPU_GPLL0 | GCC_GPU_GPLL0_DIV);
	delay(10);      /* BRANCH_HALT_DELAY: no status bit */

	gpu_wr(cc, GPUCC_GMU_CFG_RCGR, GMU_RCG_CFG_200MHZ);
	gpu_wr(cc, GPUCC_GMU_CMD_RCGR, gpu_rd(cc, GPUCC_GMU_CMD_RCGR) | RCG_CMD_UPDATE);
	if (!gpu_poll(cc, GPUCC_GMU_CMD_RCGR, RCG_CMD_UPDATE, 0, 500)) {
		printf("a618: GMU RCG update timed out: cmd 0x%08x cfg 0x%08x\n",
		    gpu_rd(cc, GPUCC_GMU_CMD_RCGR), gpu_rd(cc, GPUCC_GMU_CFG_RCGR));
		return false;
	}
	printf("a618: GMU RCG 200 MHz: cmd 0x%08x cfg 0x%08x\n",
	    gpu_rd(cc, GPUCC_GMU_CMD_RCGR), gpu_rd(cc, GPUCC_GMU_CFG_RCGR));

	/* gpu_cc_sc7180_probe: recommended wake/sleep settings of gpu_cc_cx_gmu_clk. */
	gpu_wr(cc, GPUCC_CX_GMU_CBCR, gpu_rd(cc, GPUCC_CX_GMU_CBCR) | CX_GMU_CBCR_WAKE_SLEEP);

	bool ok = gpu_branch_on(cc, gpucc_cbcr[CC_AHB].off, "ahb");
	gpu_branch_on(cc, gpucc_cbcr[CC_CRC_AHB].off, "crc_ahb");
	ok &= gpu_branch_on(cc, gpucc_cbcr[CC_CXO].off, "cxo");
	ok &= gpu_branch_on(cc, gpucc_cbcr[CC_CX_GMU].off, "cx_gmu");
	/* Bus clocks: their status may lag the vote; logged, not required. */
	gpu_branch_on(gcc, GCC_GPU_MEMNOC_GFX_CBCR, "memnoc_gfx");
	gpu_branch_on(gcc, GCC_DDRSS_GPU_AXI_CBCR, "ddrss_gpu_axi");
	return ok;
}

/* ------------------------------------------------------------------ */
/* GPU SMMU (0x05040000, qcom,smmu-v2, kernel-owned)                   */
/* ------------------------------------------------------------------ */

#define SMMU_PA                 0x05040000
#define SMMU_SIZE               0x00010000
#define SMMU_PAGE               0x1000
#define SMMU_GR1                SMMU_PAGE
#define SMMU_sCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_IDR2               0x028
#define SMMU_sGFAR_LO           0x040
#define SMMU_sGFAR_HI           0x044
#define SMMU_sGFSR              0x048
#define SMMU_sGFSYNR0           0x050
#define SMMU_sGFSYNR1           0x054
#define SMMU_sGFSYNR2           0x058
#define SMMU_TLBIALLNSNH        0x068
#define SMMU_sTLBGSYNC          0x070
#define SMMU_sTLBGSTATUS        0x074
#define SMMU_SMR(n)             (0x800 + 4u * (n))
#define SMMU_S2CR(n)            (0xc00 + 4u * (n))
#define SMMU_CBAR(n)            (4u * (n))              /* in global space 1 */
#define SMMU_CBA2R(n)           (0x800 + 4u * (n))      /* in global space 1 */
#define SMMU_CB(n)              (0x8000 + SMMU_PAGE * (n))
#define SMMU_MICRO_MMU_CTRL     (6 * SMMU_PAGE)
#define MICRO_MMU_HALT_REQ      (1u << 2)
#define MICRO_MMU_IDLE          (1u << 3)
#define SMMU_CB_SCTLR           0x000
#define SMMU_CB_ACTLR           0x004
#define SMMU_CB_TTBCR2          0x010
#define SMMU_CB_TTBR0           0x020
#define SMMU_CB_TCR             0x030
#define SMMU_CB_MAIR0           0x038
#define SMMU_CB_MAIR1           0x03c
#define SMMU_CB_FSR             0x058
#define SMMU_CB_FAR             0x060
#define SMMU_CB_FSYNR0          0x068
#define SMMU_CB_TLBIALL         0x618
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4

#define GMU_CB                  0
#define GMU_ASID                (GMU_CB + 1)
#define GMU_SMR_IDX             0       /* SMR 0: gmu_kernel (5), SMR 1: gmu_user (4) */
#define GMU_SID_KERNEL          5
#define GMU_SID_USER            4
#define CP_CB                   1u
#define CP_ASID                 2u
#define CP_SMR                  2u      /* gfx3d_user, stream ID 0 */
#define CBA2R_RW64_64BIT        1u
#define CBAR_S1_BYPASS_S2       ((1u << 16) | (3u << 8) | (0xfu << 12))
#define TTBCR_CB                ((2u << 12) | (0u << 10) | (0u << 8) | (0u << 14) | (1u << 23) | 32u)
#define TTBCR2_CB               (1u | (7u << 15) | (1u << 4))
#define MAIR0_CB                0x0004ff44u     /* 0 NC, 1 WBRWA, 2 device */
#define ACTLR_QCOM              ((1u << 28) | (1u << 29) | (1u << 30))
/* M TRE AFE CFRE CFIE ASIDPNE, bypass NSH; no CFCFG: a faulting access terminates instead of stalling */
#define SCTLR_CB                ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6) | (1u << 12) | (3u << 22))
#define S2CR_TRANS_CB(cb)       ((3u << 8) | (cb))
#define SMR_VALID               (1u << 31)

/* Live DT kgsl_smmu attach-impl-defs: <offset value> pairs (identical on SM7150). */
static const uint32_t smmu_impl_defs[][2] = {
	{ 0x6000, 0x2378 }, { 0x6060, 0x1055 }, { 0x678c, 0x08 }, { 0x6794, 0x28 },
	{ 0x6800, 0x06 }, { 0x6900, 0x3ff }, { 0x6924, 0x204 }, { 0x6928, 0x11000 },
	{ 0x6930, 0x800 }, { 0x6960, 0xffffffff }, { 0x6b64, 0x1a5551 }, { 0x6b68, 0x9a82a382 },
};

#define PTE_TABLE               3ull
/* AF SH_OS AP_UNPRIV nG, MAIR attr 0 (non-cacheable), 4 KiB page */
#define PTE_PAGE_NC             (3ull | (1ull << 10) | (2ull << 8) | (1ull << 6) | (1ull << 11))
#define PTE_RDONLY              (1ull << 7)
#define PA_MASK                 ((1ull << 36) - 0x1000ull)

static bool
smmu_map(void)
{
	if (!smmu_base) {
		smmu_base = ml_io_map(SMMU_PA, SMMU_SIZE);
	}
	return smmu_base != 0;
}

/* Read-only dump; needs GCC_GPU_MEMNOC_GFX_CLK (the SMMU "bus" clock) running. */
static void
gpu_smmu_probe(void)
{
	if (gpu_rd(gcc, GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_CLK_OFF) {
		printf("a618: SMMU clock off; SMMU not read\n");
		return;
	}
	if (!smmu_map()) {
		printf("a618: SMMU map failed\n");
		return;
	}
	vm_offset_t smmu = smmu_base;
	next("read the SMMU's identification");
	uint32_t id0 = gpu_rd(smmu, SMMU_IDR0), id1 = gpu_rd(smmu, SMMU_IDR1);
	unsigned nsmr = id0 & 0xff, ncb = id1 & 0xff;
	uint32_t page = (id1 & (1u << 31)) ? 0x10000 : 0x1000;
	uint32_t cb_base = page << (((id1 >> 28) & 7) + 1);
	printf("a618: SMMU sCR0 0x%08x IDR0 0x%08x IDR1 0x%08x IDR2 0x%08x: %u SMRs, %u CBs, page 0x%x, CBs at +0x%x\n",
	    gpu_rd(smmu, SMMU_sCR0), id0, id1, gpu_rd(smmu, SMMU_IDR2), nsmr, ncb, page, cb_base);
	next("read the SMMU's streams");
	for (unsigned i = 0; i < nsmr && SMMU_S2CR(i) < page; i++) {
		uint32_t smr = gpu_rd(smmu, SMMU_SMR(i)), s2cr = gpu_rd(smmu, SMMU_S2CR(i));
		if (smr || s2cr) {
			printf("a618: SMMU SMR%-2u 0x%08x (%s id 0x%x mask 0x%x) S2CR 0x%08x (type %u cb %u)\n",
			    i, smr, (smr & SMR_VALID) ? "valid" : "invalid", smr & 0x7fff, (smr >> 16) & 0x7fff,
			    s2cr, (s2cr >> 16) & 3, s2cr & 0xff);
		}
	}
	/*
	 * Contexts 0 and 1 only, the two used here: a read of the third is never answered on this phone, and stops the whole
	 * SoC (found by timing the watchdog's restart). It is most likely the secure world's.
	 */
	for (unsigned i = 0; i < ncb && i < 2; i++) {
		next("read the SMMU's context %u", i);
		uint32_t cb = cb_base + i * page;
		if (cb + page > SMMU_SIZE || page + SMMU_CBAR(i) >= cb_base) {
			printf("a618: SMMU CB%u outside the 0x%x mapping\n", i, SMMU_SIZE);
			break;
		}
		printf("a618: SMMU CB%-2u CBAR 0x%08x SCTLR 0x%08x TCR 0x%08x TTBR0 0x%08x%08x FSR 0x%08x\n",
		    i, gpu_rd(smmu, page + SMMU_CBAR(i)), gpu_rd(smmu, cb + SMMU_CB_SCTLR),
		    gpu_rd(smmu, cb + SMMU_CB_TCR), gpu_rd(smmu, cb + SMMU_CB_TTBR0 + 4),
		    gpu_rd(smmu, cb + SMMU_CB_TTBR0), gpu_rd(smmu, cb + SMMU_CB_FSR));
	}
}

static void
gpu_smmu_faults(void)
{
	if (!smmu_map()) {
		return;
	}
	printf("a618: SMMU sGFSR 0x%08x sGFSYNR0 0x%08x sGFSYNR1 0x%08x sGFSYNR2 0x%08x sGFAR 0x%08x%08x\n",
	    gpu_rd(smmu_base, SMMU_sGFSR), gpu_rd(smmu_base, SMMU_sGFSYNR0), gpu_rd(smmu_base, SMMU_sGFSYNR1),
	    gpu_rd(smmu_base, SMMU_sGFSYNR2), gpu_rd(smmu_base, SMMU_sGFAR_HI), gpu_rd(smmu_base, SMMU_sGFAR_LO));
}

static void
gpu_smmu_cb_faults(unsigned cb)
{
	if (!smmu_map()) {
		return;
	}
	vm_offset_t b = smmu_base + SMMU_CB(cb);
	printf("a618: SMMU CB%u FSR 0x%08x FSYNR0 0x%08x FAR 0x%08x%08x\n", cb,
	    gpu_rd(b, SMMU_CB_FSR), gpu_rd(b, SMMU_CB_FSYNR0), gpu_rd(b, SMMU_CB_FAR + 4), gpu_rd(b, SMMU_CB_FAR));
}

static bool
smmu_sync(vm_offset_t base, uint32_t sync, uint32_t status)
{
	gpu_wr(base, sync, 0);
	if (!gpu_poll(base, status, 1, 0, 10000)) {
		printf("a618: SMMU TLB sync timed out (0x%x)\n", sync);
		return false;
	}
	return true;
}

/* arm_smmu_write_sme: S2CR, then SMR, then read both back with the global fault status. */
static bool
smmu_write_sme(unsigned idx, uint32_t s2cr, uint32_t smr, const char *what)
{
	vm_offset_t smmu = smmu_base;
	next("the SMMU's stream entry %u", idx);
	uint32_t gfsr0 = gpu_rd(smmu, SMMU_sGFSR);

	gpu_wr(smmu, SMMU_sGFSR, gfsr0);                       /* write 1 to clear */
	gpu_wr(smmu, SMMU_S2CR(idx), s2cr);
	gpu_wr(smmu, SMMU_SMR(idx), smr);
	uint32_t gfsr = gpu_rd(smmu, SMMU_sGFSR);
	uint32_t rs2 = gpu_rd(smmu, SMMU_S2CR(idx)), rsmr = gpu_rd(smmu, SMMU_SMR(idx));
	printf("a618: SMR%u (%s) wrote S2CR 0x%08x SMR 0x%08x, reads S2CR 0x%08x SMR 0x%08x; sGFSR 0x%08x -> 0x%08x sGFSYNR0 0x%08x\n",
	    idx, what, s2cr, smr, rs2, rsmr, gfsr0, gfsr, gpu_rd(smmu, SMMU_sGFSYNR0));
	return rs2 == s2cr && rsmr == smr && gfsr == 0;
}

/*
 * qsmmuv2_device_reset: the DT attach-impl-defs go in while the micro-MMU is
 * halted. Done once, before the first context bank.
 */
static bool
smmu_impl_init(void)
{
	static bool done;
	vm_offset_t smmu = smmu_base;

	if (done) {
		return true;
	}
	next("the SMMU's own settings");
	gpu_wr(smmu, SMMU_MICRO_MMU_CTRL, gpu_rd(smmu, SMMU_MICRO_MMU_CTRL) | MICRO_MMU_HALT_REQ);
	if (!gpu_poll(smmu, SMMU_MICRO_MMU_CTRL, MICRO_MMU_IDLE, MICRO_MMU_IDLE, 30000)) {
		printf("a618: SMMU did not halt (0x%08x)\n", gpu_rd(smmu, SMMU_MICRO_MMU_CTRL));
		gpu_wr(smmu, SMMU_MICRO_MMU_CTRL, gpu_rd(smmu, SMMU_MICRO_MMU_CTRL) & ~MICRO_MMU_HALT_REQ);
		return false;
	}
	for (unsigned i = 0; i < sizeof(smmu_impl_defs) / sizeof(smmu_impl_defs[0]); i++) {
		gpu_wr(smmu, smmu_impl_defs[i][0], smmu_impl_defs[i][1]);
	}
	gpu_wr(smmu, SMMU_MICRO_MMU_CTRL, gpu_rd(smmu, SMMU_MICRO_MMU_CTRL) & ~MICRO_MMU_HALT_REQ);
	printf("a618: SMMU resumed: MICRO_MMU_CTRL 0x%08x sCR0 0x%08x\n",
	    gpu_rd(smmu, SMMU_MICRO_MMU_CTRL), gpu_rd(smmu, SMMU_sCR0));
	done = true;
	return true;
}

/* Context bank cb with a stage-1 AArch64 4 KiB table at l1_pa (arm_smmu_write_context_bank). */
static bool
smmu_context_bank(unsigned cb, unsigned asid, uint64_t l1_pa)
{
	vm_offset_t smmu = smmu_base, b = smmu + SMMU_CB(cb);
	uint64_t ttbr = l1_pa | ((uint64_t)asid << 48);

	if (gpu_rd(b, SMMU_CB_SCTLR) != 0 || gpu_rd(b, SMMU_CB_TTBR0) != 0 || gpu_rd(b, SMMU_CB_TTBR0 + 4) != 0) {
		printf("a618: SMMU CB%u already in use; not touched\n", cb);
		return false;
	}
	next("the SMMU's context %u", cb);
	gpu_wr(smmu, SMMU_GR1 + SMMU_CBA2R(cb), CBA2R_RW64_64BIT);
	gpu_wr(smmu, SMMU_GR1 + SMMU_CBAR(cb), CBAR_S1_BYPASS_S2);
	gpu_wr(b, SMMU_CB_TTBCR2, TTBCR2_CB);
	gpu_wr(b, SMMU_CB_TCR, TTBCR_CB);
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint64_t *)(b + SMMU_CB_TTBR0) = ttbr;
	__asm__ volatile ("dsb osh" ::: "memory");
	gpu_wr(b, SMMU_CB_MAIR0, MAIR0_CB);
	gpu_wr(b, SMMU_CB_MAIR1, 0);
	gpu_wr(b, SMMU_CB_ACTLR, ACTLR_QCOM);
	gpu_wr(b, SMMU_CB_FSR, gpu_rd(b, SMMU_CB_FSR));        /* write 1 to clear */
	gpu_wr(b, SMMU_CB_TLBIALL, 0);
	if (!smmu_sync(b, SMMU_CB_TLBSYNC, SMMU_CB_TLBSTATUS)) {
		return false;
	}
	gpu_wr(b, SMMU_CB_SCTLR, SCTLR_CB);
	printf("a618: SMMU CB%u: SCTLR 0x%08x TCR 0x%08x TCR2 0x%08x TTBR0 0x%08x%08x MAIR0 0x%08x\n",
	    cb, gpu_rd(b, SMMU_CB_SCTLR), gpu_rd(b, SMMU_CB_TCR), gpu_rd(b, SMMU_CB_TTBCR2),
	    gpu_rd(b, SMMU_CB_TTBR0 + 4), gpu_rd(b, SMMU_CB_TTBR0), gpu_rd(b, SMMU_CB_MAIR0));
	return gpu_rd(b, SMMU_CB_SCTLR) == SCTLR_CB && gpu_rd(b, SMMU_CB_TTBR0) == (uint32_t)ttbr &&
	       gpu_rd(b, SMMU_CB_TTBR0 + 4) == (uint32_t)(ttbr >> 32);
}

/* ------------------------------------------------------------------ */
/* GMU memory (dummy page, HFI queues, crash dump, log) and tables     */
/* ------------------------------------------------------------------ */

/*
 * GMU VAs as KGSL's allocator gives the uncached kernel buffers (one 1 MiB
 * slot each, in allocation order): dummy 0x60000000, HFI 0x60100000, dump
 * 0x60200000, log 0x60300000. Same on a618 and a630.
 */
#define GMEM_SIZE               0x10000
#define GMEM_L1                 0x0000
#define GMEM_L2                 0x1000
#define GMEM_L3A                0x2000          /* 0x60000000-0x601fffff */
#define GMEM_L3B                0x3000          /* 0x60200000-0x603fffff */
#define GMEM_DUMMY              0x4000
#define GMEM_HFI                0x5000
#define GMEM_HFI_SIZE           0x5000
#define GMEM_DUMP               0xa000
#define GMEM_DUMP_SIZE          0x4000
#define GMEM_LOG                0xe000
#define GMU_VA_DUMMY            0x60000000u
#define GMU_VA_HFI              0x60100000u
#define GMU_VA_DUMP             0x60200000u
#define GMU_VA_LOG              0x60300000u

static vm_offset_t gmem;
static uint64_t gmem_pa;

static uint32_t gm_rd(uint32_t off) { return gpu_rd(gmem, off); }
static void gm_wr(uint32_t off, uint32_t v) { gpu_wr(gmem, off, v); }

static void
pte_wr(vm_offset_t base, uint32_t off, uint64_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint64_t *)(base + off) = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static void
gm_map(uint32_t va, uint32_t off, uint32_t size)
{
	for (uint32_t done = 0; done < size; done += 0x1000) {
		uint32_t v = va + done;
		uint32_t l3 = ((v >> 21) & 0x1ff) == ((GMU_VA_DUMMY >> 21) & 0x1ff) ? GMEM_L3A : GMEM_L3B;
		pte_wr(gmem, l3 + 8 * ((v >> 12) & 0x1ff), (gmem_pa + off + done) | PTE_PAGE_NC);
	}
}

static bool
gpu_gmem_alloc(void)
{
	if (gmem) {
		return true;
	}
	if (!dma_alloc(GMEM_SIZE, &gmem, &gmem_pa)) {
		gmem = 0;
		return false;
	}
	/* 32-bit VA, 4 KiB granule: walks start at level 1 (VA[31:30]). */
	pte_wr(gmem, GMEM_L1 + 8 * (GMU_VA_HFI >> 30), (gmem_pa + GMEM_L2) | PTE_TABLE);
	pte_wr(gmem, GMEM_L2 + 8 * ((GMU_VA_DUMMY >> 21) & 0x1ff), (gmem_pa + GMEM_L3A) | PTE_TABLE);
	pte_wr(gmem, GMEM_L2 + 8 * ((GMU_VA_DUMP >> 21) & 0x1ff), (gmem_pa + GMEM_L3B) | PTE_TABLE);
	gm_map(GMU_VA_DUMMY, GMEM_DUMMY, 0x1000);
	gm_map(GMU_VA_HFI, GMEM_HFI, GMEM_HFI_SIZE);
	gm_map(GMU_VA_DUMP, GMEM_DUMP, GMEM_DUMP_SIZE);
	gm_map(GMU_VA_LOG, GMEM_LOG, 0x1000);
	printf("a618: GMU memory at 0x%llx: dummy 0x%08x, HFI 0x%08x, dump 0x%08x, log 0x%08x\n",
	    gmem_pa, GMU_VA_DUMMY, GMU_VA_HFI, GMU_VA_DUMP, GMU_VA_LOG);
	return true;
}

/* GMU context bank 0 translating stream IDs 5 and 4 (exact SMRs, mask 0). */
static bool
gpu_smmu_gmu(void)
{
	if (!smmu_map()) {
		return false;
	}
	vm_offset_t smmu = smmu_base;
	unsigned nsmr = gpu_rd(smmu, SMMU_IDR0) & 0xff;
	if (nsmr < 3) {
		printf("a618: SMMU has only %u SMRs\n", nsmr);
		return false;
	}
	if (((gpu_rd(smmu, SMMU_SMR(GMU_SMR_IDX)) | gpu_rd(smmu, SMMU_SMR(GMU_SMR_IDX + 1))) & SMR_VALID)) {
		printf("a618: SMMU SMR%u-%u already in use; not touched\n", GMU_SMR_IDX, GMU_SMR_IDX + 1);
		return false;
	}
	if (!smmu_impl_init() || !smmu_context_bank(GMU_CB, GMU_ASID, gmem_pa + GMEM_L1)) {
		return false;
	}
	static const uint32_t sids[] = { GMU_SID_KERNEL, GMU_SID_USER };
	bool routed = true;
	for (unsigned i = 0; i < 2; i++) {
		routed &= smmu_write_sme(GMU_SMR_IDX + i, S2CR_TRANS_CB(GMU_CB), SMR_VALID | sids[i], "GMU");
	}
	gpu_wr(smmu, SMMU_TLBIALLNSNH, 0);
	if (!smmu_sync(smmu, SMMU_sTLBGSYNC, SMMU_sTLBGSTATUS)) {
		return false;
	}
	if (!routed) {
		/* 0083 on sweet: a masked SMR read back 0 and the SoC reset after the GMU boot. */
		printf("a618: VALID SMRs for the GMU stream IDs do not stick; GMU not booted\n");
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* GMU RSC / PDC microcode                                             */
/* ------------------------------------------------------------------ */

static void
pdc_tcs_cmd(vm_offset_t cfg, uint32_t msgid0, unsigned n, uint32_t addr, uint32_t data)
{
	uint32_t r = msgid0 + n * PDC_CMD_OFFSET;
	gpu_wr(cfg, R(r), 0x10108);
	gpu_wr(cfg, R(r + 1), addr);
	gpu_wr(cfg, R(r + 2), data);
}

/*
 * a6xx_gmu_rpmh_init for a618: RSC handshake and sequencer, PDC sequencer and
 * the TCS1 (power down) / TCS3 (power up) RPMh commands. The addresses are the
 * cmd-db ones (Linux hardcodes 0x30010 mx.lvl, 0x30000 cx.lvl, 0x30090 gfx.lvl
 * for a618, which differs from a630 in the third address and in TCS3's cx data).
 */
static bool
gpu_gmu_rpmh_ucode(void)
{
	static const uint32_t rsc_seq[] = { 0xa7a506a0, 0xa1e6a6e7, 0xa2e081e1, 0xe9a982e2, 0x0020e8a8 };
	static const uint32_t pdc_seq[] = { 0xfebea1e1, 0xa5a4a3a2, 0x8382a6e0, 0xbce3e284, 0x002081fc };
	uint32_t mx = 0x30010, cx = 0x30000, gfx = 0x30090, a;
	uint16_t lv[16];
	unsigned n;
	vm_offset_t cfg = ml_io_map(PDC_CFG_PA, PDC_SIZE), seq = ml_io_map(PDC_SEQ_PA, PDC_SIZE);

	if (cfg == 0 || seq == 0) {
		printf("a618: PDC map failed\n");
		return false;
	}
	const struct { const char *name; uint32_t *addr; uint32_t linux_addr; } arcs[] = {
		{ "mx.lvl", &mx, 0x30010 }, { "cx.lvl", &cx, 0x30000 }, { "gfx.lvl", &gfx, 0x30090 },
	};
	for (unsigned i = 0; i < 3; i++) {
		if (cmddb_lookup(arcs[i].name, &a, lv, 16, &n) == (int)CMDDB_SLAVE_ARC) {
			*arcs[i].addr = a;
		}
		printf("a618: PDC %s address 0x%05x%s\n", arcs[i].name, *arcs[i].addr,
		    *arcs[i].addr == arcs[i].linux_addr ? " (as Linux)" : " (cmd-db; differs from the Linux constant)");
	}
	next("the RSC's sequence");
	gpu_wr(gmu, RSCC(RSCC_RSC_STATUS0_DRV0), 1u << 24);    /* no SDE clock gating */
	gpu_wr(gmu, RSCC(RSCC_PDC_SLAVE_ID_DRV0), 1);
	for (unsigned i = 0; i < 3; i++) {
		gpu_wr(gmu, RSCC(RSCC_HIDDEN_TCS_CMD0_DATA + i * RSC_CMD_OFFSET), i == 2 ? 0x80000000u : 0);
		gpu_wr(gmu, RSCC(RSCC_HIDDEN_TCS_CMD0_ADDR + i * RSC_CMD_OFFSET), 0);
	}
	gpu_wr(gmu, RSCC(RSCC_OVERRIDE_START_ADDR), 0);
	gpu_wr(gmu, RSCC(RSCC_PDC_SEQ_START_ADDR), 0x4520);
	gpu_wr(gmu, RSCC(RSCC_PDC_MATCH_VALUE_LO), 0x4510);
	gpu_wr(gmu, RSCC(RSCC_PDC_MATCH_VALUE_HI), 0x4514);
	for (unsigned i = 0; i < sizeof(rsc_seq) / sizeof(rsc_seq[0]); i++) {
		gpu_wr(gmu, RSCC(RSCC_SEQ_MEM_0_DRV0 + i), rsc_seq[i]);
	}
	next("the PDC's sequence");
	for (unsigned i = 0; i < sizeof(pdc_seq) / sizeof(pdc_seq[0]); i++) {
		gpu_wr(seq, R(i), pdc_seq[i]);                  /* PDC_GPU_SEQ_MEM_0 + i */
	}
	gpu_wr(cfg, R(PDC_GPU_TCS1_CMD_ENABLE_BANK), 7);
	gpu_wr(cfg, R(PDC_GPU_TCS1_CMD_WAIT_FOR_CMPL_BANK), 0);
	gpu_wr(cfg, R(PDC_GPU_TCS1_CONTROL), 0);
	pdc_tcs_cmd(cfg, PDC_GPU_TCS1_CMD0_MSGID, 0, mx, 1);
	pdc_tcs_cmd(cfg, PDC_GPU_TCS1_CMD0_MSGID, 1, cx, 0);
	pdc_tcs_cmd(cfg, PDC_GPU_TCS1_CMD0_MSGID, 2, gfx, 0);
	gpu_wr(cfg, R(PDC_GPU_TCS3_CMD_ENABLE_BANK), 7);
	gpu_wr(cfg, R(PDC_GPU_TCS3_CMD_WAIT_FOR_CMPL_BANK), 0);
	gpu_wr(cfg, R(PDC_GPU_TCS3_CONTROL), 0);
	pdc_tcs_cmd(cfg, PDC_GPU_TCS3_CMD0_MSGID, 0, mx, 2);
	pdc_tcs_cmd(cfg, PDC_GPU_TCS3_CMD0_MSGID, 1, cx, 2);    /* 3 on the 630 */
	pdc_tcs_cmd(cfg, PDC_GPU_TCS3_CMD0_MSGID, 2, gfx, 3);
	gpu_wr(cfg, R(PDC_GPU_SEQ_START_ADDR), 0);
	gpu_wr(cfg, R(PDC_GPU_ENABLE_PDC), PDC_ENABLE_REG_VALUE);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

/* a6xx_rpmh_start: wake the GPU RSC; failure is logged but not fatal (the A618 flow never did this). */
static void
gpu_rpmh_start(void)
{
	next("wake the RSC");
	gpu_wr(gmu, GMU_RSCC_CONTROL_REQ, 1u << 1);
	bool ack = gpu_poll(gmu, GMU_RSCC_CONTROL_ACK, 1u << 1, 1u << 1, 10000);
	bool idle = gpu_poll(gmu, RSCC(RSCC_SEQ_BUSY_DRV0), 0xffffffffu, 0, 10000);
	gpu_wr(gmu, GMU_RSCC_CONTROL_REQ, 0);
	printf("a618: RSC wake: ack=%u sequencer idle=%u (CONTROL_ACK 0x%08x SEQ_BUSY 0x%08x)\n",
	    ack, idle, gpu_rd(gmu, GMU_RSCC_CONTROL_ACK), gpu_rd(gmu, RSCC(RSCC_SEQ_BUSY_DRV0)));
}

/* ------------------------------------------------------------------ */
/* GMU boot                                                            */
/* ------------------------------------------------------------------ */

#define GMU_TCM_BOOT            2
#define GMU_COLD_BOOT           1
#define GMU_BOOT_DONE           0xbabeface
#define GMU_START_TIMEOUT_US    100000
#define GMU_FENCE_RANGE0        ((1u << 31) | (0xau << 18) | 0xa0u)   /* a6xx_gmu_fw_start, non-a7xx */
#define GMU_RPMH_ENABLE_MASK    0xf11u          /* interface, LLC, DDR, MX, CX, GFX vote enables */
#define GMU_FW_VERSION_WANTED   0x100a0000u     /* a6xx_hfi_get_fw_version: 1.10 */

static void
gpu_gmu_state(const char *when)
{
	printf("a618: GMU %s: FW_INIT_RESULT 0x%08x SYSRESET 0x%08x GMU2HOST_INFO 0x%08x AO_HOST_INT 0x%08x RPMH_POWER_STATE 0x%08x HFI_CTRL_STATUS 0x%08x\n",
	    when, gpu_rd(gmu, GMU_CM3_FW_INIT_RESULT), gpu_rd(gmu, GMU_CM3_SYSRESET),
	    gpu_rd(gmu, GMU_GMU2HOST_INTR_INFO), gpu_rd(gmu, GMU_AO_HOST_INTERRUPT_STATUS),
	    gpu_rd(gmu, GMU_RPMH_POWER_STATE), gpu_rd(gmu, GMU_HFI_CTRL_STATUS));
}

/* Write and read back the first and last words of ITCM and DTCM, then clear them. */
static void
gpu_tcm_test(void)
{
	static const struct {
		const char *name;
		uint32_t    base;
	} tcm[] = { { "ITCM", GMU_CM3_ITCM }, { "DTCM", GMU_CM3_DTCM } };
	uint32_t sysreset = gpu_rd(gmu, GMU_CM3_SYSRESET);

	if (sysreset != 1) {
		printf("a618: CM3_SYSRESET 0x%08x, GMU core not held in reset; TCM not written\n", sysreset);
		return;
	}
	for (unsigned t = 0; t < 2; t++) {
		next("the GMU's memory %s", tcm[t].name);
		uint32_t offs[] = { 0, 4, 8, 12, GMU_TCM_SIZE - 4 }, bad = 0;
		for (unsigned i = 0; i < 5; i++) {
			gpu_wr(gmu, tcm[t].base + offs[i], 0x5ee70000u | (t << 12) | offs[i]);
		}
		for (unsigned i = 0; i < 5; i++) {
			uint32_t want = 0x5ee70000u | (t << 12) | offs[i], got = gpu_rd(gmu, tcm[t].base + offs[i]);
			if (got != want) {
				printf("a618: %s +0x%04x wrote 0x%08x read 0x%08x\n", tcm[t].name, offs[i], want, got);
				bad++;
			}
			gpu_wr(gmu, tcm[t].base + offs[i], 0);
		}
		printf("a618: %s write/readback %s\n", tcm[t].name, bad ? "FAILED" : "ok");
	}
}

/* HFI queue table at GMEM_HFI: legacy (a630/a615-family) queue ids. */
#define HFI_QUEUES              4
#define HFI_QTBL_HDR_DW         6
#define HFI_QHDR_DW             12
#define HFI_QUEUE_DW            1024
#define HFI_QUEUE_OFF(i)        (0xe0u + 0x1000u * (i))
#define HFI_CMD_ID              0
#define HFI_MSG_ID              1
#define HFI_DBG_ID              2
#define QH_STATUS               0
#define QH_START_ADDR           1
#define QH_TYPE                 2
#define QH_QUEUE_SIZE           3
#define QH_RX_WM                6
#define QH_TX_WM                7
#define QH_RX_REQ               8
#define QH_READ_INDEX           10
#define QH_WRITE_INDEX          11

static void
gpu_hfi_table(void)
{
	static const struct {
		uint32_t idx, pri, status;
	} q[HFI_QUEUES] = {
		{ 0, 10, 1 },   /* CMD */
		{ 4, 10, 1 },   /* MSG, HFI_MSG_IDX_LEGACY */
		{ 5, 40, 1 },   /* DBG, HFI_DBG_IDX_LEGACY */
		{ 1, 20, 0 },   /* DSP 0, disabled */
	};
	uint32_t t = GMEM_HFI;

	gm_wr(t + 0, 0);                                        /* version */
	gm_wr(t + 4, HFI_QTBL_HDR_DW + HFI_QUEUES * HFI_QHDR_DW);
	gm_wr(t + 8, HFI_QTBL_HDR_DW);                          /* qhdr0_offset */
	gm_wr(t + 12, HFI_QHDR_DW);
	gm_wr(t + 16, HFI_QUEUES);
	gm_wr(t + 20, HFI_QUEUES);
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		uint32_t h = t + 4 * (HFI_QTBL_HDR_DW + i * HFI_QHDR_DW);
		for (unsigned w = 0; w < HFI_QHDR_DW; w++) {
			gm_wr(h + 4 * w, 0);
		}
		gm_wr(h + 4 * QH_STATUS, q[i].status);
		gm_wr(h + 4 * QH_START_ADDR, GMU_VA_HFI + HFI_QUEUE_OFF(i));
		gm_wr(h + 4 * QH_TYPE, q[i].idx | (q[i].pri << 8));
		gm_wr(h + 4 * QH_QUEUE_SIZE, HFI_QUEUE_DW);
		gm_wr(h + 4 * QH_RX_WM, 1);
		gm_wr(h + 4 * QH_TX_WM, 1);
		gm_wr(h + 4 * QH_RX_REQ, 1);
	}
}

/* (a file of the image is wherever the image has it: not always at an address of whole words) */
static uint32_t
gmu_word(const uint32_t *fw, unsigned i)
{
	uint32_t v;

	memcpy(&v, (const uint8_t *)(uintptr_t)fw + 4 * i, 4);
	return v;
}

/*
 * Cold boot; with hold the GMU is put back into reset after reporting.
 * a6xx_gmu_fw_start (legacy) + a6xx_gmu_start of Linux.
 */
static bool
gpu_gmu_boot(const uint32_t *fw, size_t size, bool hold)
{
	unsigned bad = 0;

	if (size == 0 || size > 2 * GMU_TCM_SIZE || (size & 3)) {
		printf("a618: gmu firmware size %lu invalid (max 0x%x, multiple of 4)\n", (unsigned long)size, 2 * GMU_TCM_SIZE);
		return false;
	}
	if (gpu_rd(gmu, GMU_CM3_SYSRESET) != 1) {
		printf("a618: GMU core not held in reset; not booted\n");
		return false;
	}
	gpu_smmu_faults();
	gpu_wr(gmu, GMU_GENERAL_7, 1);                          /* TCM retention */
	if (!gpu_gmu_rpmh_ucode()) {
		return false;
	}
	gpu_rpmh_start();
	next("the GMU's firmware into its memories");
	/* a6xx_gmu_fw_load legacy: the raw image from ITCM_START on, running on into the DTCM. */
	for (unsigned i = 0; i < size / 4; i++) {
		gpu_wr(gmu, GMU_CM3_ITCM + 4 * i, gmu_word(fw, i));
	}
	for (unsigned i = 0; i < size / 4; i++) {
		bad += gpu_rd(gmu, GMU_CM3_ITCM + 4 * i) != gmu_word(fw, i);
	}
	printf("a618: GMU firmware %lu bytes loaded, %u words differ on readback\n", (unsigned long)size, bad);
	if (bad) {
		return false;
	}
	/* a6xx_gmu_start: newer firmware (DTCM word 0xff8 above 0x20010004) reports 0x100 under mask 0x1ff. */
	uint32_t fwid = gpu_rd(gmu, GMU_CM3_DTCM + 4 * 0xff8), mask = 0xffffffffu, done = GMU_BOOT_DONE;
	if (fwid > 0x20010004u) {
		mask = 0x1ff;
		done = 0x100;
	}
	printf("a618: GMU firmware id word 0x%08x: boot result expected 0x%x under mask 0x%x\n", fwid, done, mask);
	gpu_wr(gmu, GMU_CM3_FW_INIT_RESULT, 0);
	gpu_wr(gmu, GMU_CM3_BOOT_CONFIG, GMU_TCM_BOOT);
	gpu_wr(gmu, GMU_HFI_QTBL_ADDR, GMU_VA_HFI);
	gpu_wr(gmu, GMU_HFI_QTBL_INFO, 1);
	gpu_wr(gmu, GMU_AHB_FENCE_RANGE_0, GMU_FENCE_RANGE0);
	gpu_wr(gmu, GMU_CM3_CFG, 0x4052);                       /* reset value, no NMI */
	gpu_wr(gmu, GMU_HFI_SFR_ADDR, A618_GMU_CHIPID);
	gpu_wr(gmu, GMU_PWR_COL_CP_MSG, GMU_VA_LOG | 0);        /* log: one 4 KiB unit */
	/* a6xx_gmu_power_config, idle level ACTIVE: caches off, RPMh client on. */
	gpu_wr(gmu, GMU_SYS_BUS_CONFIG, 1);
	gpu_wr(gmu, GMU_ICACHE_CONFIG, 1);
	gpu_wr(gmu, GMU_DCACHE_CONFIG, 1);
	gpu_wr(gmu, GMU_PWR_COL_INTER_FRAME_CTRL, 0x9c40400);
	gpu_wr(gmu, GMU_RPMH_CTRL, gpu_rd(gmu, GMU_RPMH_CTRL) | GMU_RPMH_ENABLE_MASK);
	gpu_gmu_state("before start");

	next("start the GMU");
	gpu_wr(gmu, GMU_CX_GMU_WFI_CONFIG, 0);
	gpu_wr(gmu, GMU_CM3_SYSRESET, 1);
	gpu_wr(gmu, GMU_PWR_COL_CP_RESP, 0);                    /* log write index */
	gpu_wr(gmu, GMU_CM3_SYSRESET, 0);
	uint64_t t0 = mach_absolute_time();
	bool booted = gpu_poll(gmu, GMU_CM3_FW_INIT_RESULT, mask, done, GMU_START_TIMEOUT_US);
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	printf("a618: GMU %s after %llu us\n", booted ? "BOOTED (FW_INIT_RESULT ok)" : "did not boot", ns / 1000);
	gpu_gmu_state("after start");
	gpu_smmu_faults();
	if (hold) {
		gpu_wr(gmu, GMU_CM3_SYSRESET, 1);
		delay(10);
		gpu_gmu_state("reset again");
	}
	return booted;
}

/* ------------------------------------------------------------------ */
/* HFI v1 messages                                                     */
/* ------------------------------------------------------------------ */

#define MSG_HDR(id, dw, type)   (((type) << 16) | (((dw) & 0xffu) << 8) | ((id) & 0xffu))
#define MSG_ID(h)               ((h) & 0xffu)
#define MSG_DW(h)               (((h) >> 8) & 0xffu)
#define MSG_TYPE(h)             (((h) >> 16) & 0xfu)
#define MSG_SEQ(h)              (((h) >> 20) & 0xfffu)
#define HFI_V1_MSG_ACK          2
#define H2F_MSG_INIT            0
#define H2F_MSG_FW_VER          1
#define H2F_MSG_BW_VOTE_TBL     3
#define H2F_MSG_PERF_TBL        4
#define H2F_MSG_TEST            5
#define HFI_IRQ_MSGQ            (1u << 0)
#define HFI_RSP_TIMEOUT_US      100000

static uint32_t hfi_seq;

static uint32_t
hfi_qh(unsigned q, unsigned word)
{
	return GMEM_HFI + 4 * (HFI_QTBL_HDR_DW + q * HFI_QHDR_DW + word);
}

static bool
hfi_write(unsigned q, uint32_t *msg, unsigned n)
{
	uint32_t base = GMEM_HFI + HFI_QUEUE_OFF(q);
	uint32_t rd = gm_rd(hfi_qh(q, QH_READ_INDEX)), wr = gm_rd(hfi_qh(q, QH_WRITE_INDEX));
	uint32_t space = wr >= rd ? HFI_QUEUE_DW - (wr - rd) : rd - wr;

	if (wr >= HFI_QUEUE_DW || space < n) {
		printf("a618: HFI queue %u full or corrupt (rd %u wr %u)\n", q, rd, wr);
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		gm_wr(base + 4 * wr, msg[i]);
		wr = (wr + 1) % HFI_QUEUE_DW;
	}
	gm_wr(hfi_qh(q, QH_WRITE_INDEX), wr);
	gpu_wr(gmu, GMU_HOST2GMU_INTR_SET, 1);                  /* after the packet and the index */
	return true;
}

static unsigned
hfi_read(unsigned q, uint32_t *out, unsigned max)
{
	uint32_t base = GMEM_HFI + HFI_QUEUE_OFF(q);
	uint32_t rd = gm_rd(hfi_qh(q, QH_READ_INDEX)), wr = gm_rd(hfi_qh(q, QH_WRITE_INDEX));

	if (rd == wr) {
		return 0;
	}
	if (rd >= HFI_QUEUE_DW || wr >= HFI_QUEUE_DW) {
		printf("a618: HFI queue %u indices out of range (rd %u wr %u)\n", q, rd, wr);
		return 0;
	}
	uint32_t hdr = gm_rd(base + 4 * rd), n = MSG_DW(hdr);
	if (n == 0 || n > max) {
		printf("a618: HFI queue %u: bad message 0x%08x at %u; queue dropped\n", q, hdr, rd);
		gm_wr(hfi_qh(q, QH_READ_INDEX), wr);
		return 0;
	}
	for (unsigned i = 0; i < n; i++) {
		out[i] = gm_rd(base + 4 * rd);
		rd = (rd + 1) % HFI_QUEUE_DW;
	}
	gm_wr(hfi_qh(q, QH_READ_INDEX), rd);
	return n;
}

static void
hfi_drain_debug(void)
{
	uint32_t m[19];
	unsigned n;

	while ((n = hfi_read(HFI_DBG_ID, m, 19)) != 0) {
		printf("a618: HFI debug 0x%08x (id %u): %08x %08x %08x %08x\n", m[0], MSG_ID(m[0]),
		    n > 1 ? m[1] : 0, n > 2 ? m[2] : 0, n > 3 ? m[3] : 0, n > 4 ? m[4] : 0);
	}
}

/* Send on the command queue, wait for the message-queue bit, return the V1 ACK of our sequence number. */
static bool
hfi_cmd(const char *name, uint32_t *msg, unsigned n, uint32_t *ack, unsigned ack_max)
{
	msg[0] = (msg[0] & 0xfffff) | (++hfi_seq << 20);
	printf("a618: HFI %s: sending 0x%08x (%u dwords)\n", name, msg[0], n);
	if (!hfi_write(HFI_CMD_ID, msg, n)) {
		return false;
	}
	if (!gpu_poll(gmu, GMU_GMU2HOST_INTR_INFO, HFI_IRQ_MSGQ, HFI_IRQ_MSGQ, HFI_RSP_TIMEOUT_US)) {
		printf("a618: HFI %s: no reply (INTR_INFO 0x%08x)\n", name, gpu_rd(gmu, GMU_GMU2HOST_INTR_INFO));
		hfi_drain_debug();
		return false;
	}
	gpu_wr(gmu, GMU_GMU2HOST_INTR_CLR, HFI_IRQ_MSGQ);
	unsigned got;
	while ((got = hfi_read(HFI_MSG_ID, ack, ack_max)) != 0) {
		if (MSG_TYPE(ack[0]) == HFI_V1_MSG_ACK && got >= 3 && MSG_SEQ(ack[1]) == MSG_SEQ(msg[0])) {
			printf("a618: HFI %s: ACK 0x%08x for 0x%08x, error %u, data 0x%08x\n",
			    name, ack[0], ack[1], ack[2], got > 3 ? ack[3] : 0);
			hfi_drain_debug();
			return ack[2] == 0;
		}
		printf("a618: HFI %s: other message 0x%08x (id %u) %08x %08x\n",
		    name, ack[0], MSG_ID(ack[0]), got > 1 ? ack[1] : 0, got > 2 ? ack[2] : 0);
	}
	printf("a618: HFI %s: interrupt but no ACK\n", name);
	hfi_drain_debug();
	return false;
}

static void
gpu_hfi_dump(void)
{
	for (unsigned q = 0; q < HFI_QUEUES; q++) {
		printf("a618: HFI queue %u: status %u rd %u wr %u drop %u rx_req %u tx_req %u\n", q,
		    gm_rd(hfi_qh(q, QH_STATUS)), gm_rd(hfi_qh(q, QH_READ_INDEX)), gm_rd(hfi_qh(q, QH_WRITE_INDEX)),
		    gm_rd(hfi_qh(q, 5)), gm_rd(hfi_qh(q, QH_RX_REQ)), gm_rd(hfi_qh(q, 9)));
	}
	printf("a618: GMU log +00: %08x %08x %08x %08x, dump +00: %08x %08x, dummy +00: %08x\n",
	    gm_rd(GMEM_LOG), gm_rd(GMEM_LOG + 4), gm_rd(GMEM_LOG + 8), gm_rd(GMEM_LOG + 12),
	    gm_rd(GMEM_DUMP), gm_rd(GMEM_DUMP + 4), gm_rd(GMEM_DUMMY));
}

/* ------------------------------------------------------------------ */
/* DCVS: GPU frequency levels and RPMh ARC votes                       */
/* ------------------------------------------------------------------ */

#define MAX_GX_LEVELS           16
#define MAX_CX_LEVELS           4
#define PERF_TBL_DW             (3 + 2 * MAX_GX_LEVELS + 2 * MAX_CX_LEVELS)
#define BW_TBL_DW               160             /* hfi_bwtable_cmd: 6 + 6 + 12 + 8 + 16 * 8 */
#define ARC_VOTE(pri, sec, vlvl) ((((vlvl) & 0xffffu) << 16) | (((sec) & 0xffu) << 8) | ((pri) & 0xffu))
#define GX_BOOT_LEVEL           1               /* lowest non-zero level */

/*
 * dt: qcom,gpu-pwrlevels, upwards after the level of 0 Hz, with the voltage levels of Linux's sc7180.dtsi. How many of
 * them this chip may use its speed bin says (dt: qcom,gpu-pwrlevel-bins; qcom,gpu-speed-bin: a fuse).
 */
static const struct {
	uint16_t mhz, vlvl;
} gpu_levels[] = {
	{ 0, 0 }, { 267, 64 }, { 355, 128 }, { 430, 192 }, { 565, 256 }, { 650, 320 }, { 800, 384 }, { 825, 416 },
};
static unsigned gpu_nlevels = 5;        /* (a bin nobody knows: up to 565 MHz) */

#define QFPROM_SPEED_BIN        0x00786004
#define SPEED_BIN(v)            (((v) >> 21) & 0xff)

static void
gpu_speed_bin(void)
{
	static const struct { uint8_t bin, levels; } bins[] = {
		{ 0, 8 }, { 0xae, 8 }, { 0xa9, 7 }, { 0x82, 5 }, { 0x6b, 4 }, { 0x9f, 6 },
	};
	vm_offset_t fuse = ml_io_map(QFPROM_SPEED_BIN & ~0xfff, 0x1000);
	uint32_t bin;

	if (fuse == 0) {
		return;
	}
	bin = SPEED_BIN(gpu_rd(fuse, QFPROM_SPEED_BIN & 0xfff));
	for (unsigned i = 0; i < sizeof(bins) / sizeof(bins[0]); i++) {
		if (bins[i].bin == bin) {
			gpu_nlevels = bins[i].levels;
		}
	}
	printf("a618: speed bin %#x: up to %u MHz\n", bin, gpu_levels[gpu_nlevels - 1].mhz);
}

static uint32_t gx_votes[MAX_GX_LEVELS], cx_votes[MAX_CX_LEVELS];
static uint32_t gx_khz[MAX_GX_LEVELS], cx_khz[MAX_CX_LEVELS];
static unsigned gx_levels;

/* setup_volt_dependency_tbl: first primary ARC index covering the level, first secondary at or above it. */
static bool
arc_vote_tbl(const char *what, const uint16_t *pri, unsigned npri, const uint16_t *sec, unsigned nsec,
    const unsigned *vlvl, unsigned n, uint32_t *votes)
{
	for (unsigned i = 0; i < n; i++) {
		unsigned k, j;
		for (k = 0; k < npri && pri[k] < vlvl[i]; k++) {
		}
		if (k == npri) {
			printf("a618: %s level %u: VLVL %u above the %u ARC levels\n", what, i, vlvl[i], npri);
			return false;
		}
		for (j = 0; j < nsec; j++) {
			if (sec[j] >= pri[k] || j + 1 == nsec) {
				break;
			}
		}
		votes[i] = ARC_VOTE(k, j == nsec ? 0 : j, pri[k]);
	}
	return true;
}

static bool
gpu_dcvs_votes(void)
{
	static const char *const arcs[] = { "gfx.lvl", "mx.lvl", "cx.lvl" };
	uint16_t lvl[3][MAX_GX_LEVELS];
	unsigned num[3], gx_vl[MAX_GX_LEVELS], cx_vl[MAX_CX_LEVELS] = { 0, 48 };   /* GMU 200 MHz = MIN_SVS */
	uint32_t addr[3];

	if (gx_levels) {
		return true;
	}
	gpu_speed_bin();
	for (unsigned a = 0; a < 3; a++) {
		if (cmddb_lookup(arcs[a], &addr[a], lvl[a], MAX_GX_LEVELS, &num[a]) != (int)CMDDB_SLAVE_ARC) {
			printf("a618: cmd-db %s lookup failed\n", arcs[a]);
			return false;
		}
		printf("a618: cmd-db %s addr 0x%05x, %u levels: %u %u %u %u %u %u %u %u %u %u\n",
		    arcs[a], addr[a], num[a], lvl[a][0], lvl[a][1], lvl[a][2], lvl[a][3], lvl[a][4], lvl[a][5],
		    lvl[a][6], lvl[a][7], lvl[a][8], lvl[a][9]);
	}
	for (unsigned i = 0; i < gpu_nlevels; i++) {
		gx_vl[i] = gpu_levels[i].vlvl;
		gx_khz[i] = gpu_levels[i].mhz * 1000u;
	}
	cx_khz[0] = 0;
	cx_khz[1] = 200000;
	if (!arc_vote_tbl("GX", lvl[0], num[0], lvl[1], num[1], gx_vl, gpu_nlevels, gx_votes) ||
	    !arc_vote_tbl("CX", lvl[2], num[2], lvl[1], num[1], cx_vl, 2, cx_votes)) {
		return false;
	}
	for (unsigned i = 0; i < gpu_nlevels; i++) {
		printf("a618: GX level %u: %u MHz VLVL %u -> vote 0x%08x (gfx %u, mx %u)\n", i,
		    gpu_levels[i].mhz, gx_vl[i], gx_votes[i], gx_votes[i] & 0xff, (gx_votes[i] >> 8) & 0xff);
	}
	for (unsigned i = 0; i < 2; i++) {
		printf("a618: CX level %u: %u MHz VLVL %u -> vote 0x%08x\n", i, cx_khz[i] / 1000, cx_vl[i], cx_votes[i]);
	}
	gx_levels = gpu_nlevels;
	return true;
}

/*
 * The bandwidth table, a618's: one level, "off", with the addresses Linux's a618_build_bw_table has. Layout: header,
 * bw_level_num, cnoc_cmds_num, ddr_cmds_num, cnoc_wait, ddr_wait, cnoc_addrs[6], cnoc_data[2][6], ddr_addrs[8],
 * ddr_data[16][8].
 */
static void
gpu_bw_table(uint32_t *m)
{
	static const char *const ddr_names[3] = { "MC0", "SH0", "ACV" };
	uint32_t ddr_addrs[3] = { 0x50000, 0x5003c, 0x5000c }, cnoc = 0x5007c, a;

	/* (cmd-db knows better than Linux's constants, which are sc7180's: this phone's CN0 is at 0x500a8, its gfx.lvl at 0x30050) */
	for (unsigned i = 0; i < 3; i++) {
		if (cmddb_lookup(ddr_names[i], &a, NULL, 0, NULL) == (int)CMDDB_SLAVE_BCM) {
			ddr_addrs[i] = a;
		}
	}
	if (cmddb_lookup("CN0", &a, NULL, 0, NULL) == (int)CMDDB_SLAVE_BCM) {
		cnoc = a;
	}
	printf("a618: bandwidth votes: ddr %#x %#x %#x, cnoc %#x\n", ddr_addrs[0], ddr_addrs[1], ddr_addrs[2], cnoc);
	bzero(m, 4 * BW_TBL_DW);
	m[0] = MSG_HDR(H2F_MSG_BW_VOTE_TBL, BW_TBL_DW, 0);
	m[1] = 1;               /* bw_level_num */
	m[2] = 1;               /* cnoc_cmds_num */
	m[3] = 3;               /* ddr_cmds_num */
	m[4] = 0x01;            /* cnoc_wait_bitmask */
	m[5] = 0x01;            /* ddr_wait_bitmask */
	m[6] = cnoc;
	m[12] = 0x40000000;
	m[18] = 0x60000001;
	for (unsigned i = 0; i < 3; i++) {
		m[24 + i] = ddr_addrs[i];
		m[32 + i] = 0x40000000;
	}
}

/* Log what cmd-db says about the neighbouring BCMs so a mismatch with the fixed table shows up. */
static void
gpu_bcm_log(void)
{
	static const char *const names[] = { "MC0", "ACV", "SH0", "SH2", "CN0", "CN1", "CN2" };
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		uint32_t a = 0;
		int kind = cmddb_lookup(names[i], &a, NULL, 0, NULL);
		printf("a618: cmd-db BCM %s: %s addr 0x%05x\n", names[i],
		    kind == (int)CMDDB_SLAVE_BCM ? "found" : "not found", kind > 0 ? a : 0);
	}
}

/* The rest of the v1 hfi_start: DCVS table, bandwidth table, H2F_MSG_TEST. */
static bool
gpu_hfi_tables(uint32_t *ack)
{
	uint32_t m[BW_TBL_DW];

	if (!gpu_dcvs_votes()) {
		return false;
	}
	bzero(m, sizeof(m));
	m[0] = MSG_HDR(H2F_MSG_PERF_TBL, PERF_TBL_DW, 0);
	m[1] = gx_levels;
	m[2] = 2;
	for (unsigned i = 0; i < gx_levels; i++) {
		m[3 + 2 * i] = gx_votes[i];
		m[4 + 2 * i] = gx_khz[i];
	}
	for (unsigned i = 0; i < 2; i++) {
		m[3 + 2 * MAX_GX_LEVELS + 2 * i] = cx_votes[i];
		m[4 + 2 * MAX_GX_LEVELS + 2 * i] = cx_khz[i];
	}
	if (!hfi_cmd("H2F_MSG_PERF_TBL", m, PERF_TBL_DW, ack, 19)) {
		return false;
	}
	gpu_bcm_log();
	gpu_bw_table(m);
	if (!hfi_cmd("H2F_MSG_BW_VOTE_TBL", m, BW_TBL_DW, ack, 19)) {
		return false;
	}
	uint32_t test[2] = { MSG_HDR(H2F_MSG_TEST, 2, 0), 0 };
	return hfi_cmd("H2F_MSG_TEST", test, 2, ack, 19);
}

/* a6xx_gmu_hfi_start, then the v1 hfi_start. */
static bool
gpu_hfi_start(void)
{
	uint32_t ack[19];
	bool done = false;

	next("start the GMU's queues");
	gpu_wr(gmu, GMU_HFI_CTRL_INIT, 1);
	if (!gpu_poll(gmu, GMU_HFI_CTRL_STATUS, 1, 1, GMU_START_TIMEOUT_US)) {
		printf("a618: HFI init failed: HFI_CTRL_STATUS 0x%08x\n", gpu_rd(gmu, GMU_HFI_CTRL_STATUS));
		gpu_smmu_cb_faults(GMU_CB);
		gpu_hfi_dump();
		return false;
	}
	uint32_t ver = gpu_rd(gmu, GMU_HFI_VERSION_INFO);
	printf("a618: HFI up: HFI_CTRL_STATUS 0x%08x, HFI version 0x%08x (major %u minor %u branch %u)\n",
	    gpu_rd(gmu, GMU_HFI_CTRL_STATUS), ver, ver >> 28, (ver >> 5) & 0x7fffff, ver & 0x1f);
	if ((ver >> 28) >= 2) {
		printf("a618: HFI v2 firmware; this driver speaks the legacy v1 protocol only\n");
		return false;
	}
	uint32_t init[5] = { MSG_HDR(H2F_MSG_INIT, 5, 0), 0, GMU_VA_DUMP, GMEM_DUMP_SIZE, GMU_COLD_BOOT };
	if (hfi_cmd("H2F_MSG_INIT", init, 5, ack, 19)) {
		uint32_t fwver[2] = { MSG_HDR(H2F_MSG_FW_VER, 2, 0), GMU_FW_VERSION_WANTED };
		if (hfi_cmd("H2F_MSG_FW_VER", fwver, 2, ack, 19)) {
			printf("a618: GMU firmware version 0x%08x: %u.%u step %u\n",
			    ack[3], ack[3] >> 28, (ack[3] >> 16) & 0xfff, ack[3] & 0xffff);
			done = gpu_hfi_tables(ack);
			if (done) {
				printf("a618: HFI start complete (DCVS, BW, TEST acknowledged)\n");
			}
		}
	}
	gpu_smmu_cb_faults(GMU_CB);
	gpu_hfi_dump();
	return done;
}

/* ------------------------------------------------------------------ */
/* GX power through the GMU (HFI_USE_REG quirk), SPTPRAC, OOB          */
/* ------------------------------------------------------------------ */

#define OOB_BOOT_OPTION         0
#define OOB_SLUMBER_OPTION      1
#define OOB_GPU                 0               /* GPU_SET: set bit 16, ack bit 24, clear bit 24 */
#define OOB_BOOT_SLUMBER        6               /* set bit 22, ack bit 30, clear bit 30 */
#define SPTPRAC_POWERON_CTRL    0x00778000u
#define SPTPRAC_POWEROFF_CTRL   0x00778001u
#define SPTPRAC_ON_MASK         0x38u
#define SPTPRAC_ON_STATUS       0x28u
#define SPTPRAC_POWEROFF_STATUS (1u << 2)
#define SPTPRAC_TIMEOUT_US      10000
#define GX_GDSC_RETAIN_FF       (1u << 11)
#define GPU_HW_SLUMBER          0xf

static bool
gmu_oob_set(unsigned req, const char *name)
{
	uint32_t set = 1u << (req + 16), check = 1u << (req + 24);

	next("ask the GMU for %s (%#x)", name, set);
	gpu_wr(gmu, GMU_HOST2GMU_INTR_SET, set);
	bool ok = gpu_poll(gmu, GMU_GMU2HOST_INTR_INFO, check, check, GMU_START_TIMEOUT_US);
	uint32_t info = gpu_rd(gmu, GMU_GMU2HOST_INTR_INFO);
	gpu_wr(gmu, GMU_GMU2HOST_INTR_CLR, check);
	printf("a618: OOB %s: %s (INTR_INFO 0x%08x, RPMH_POWER_STATE 0x%x, SPTPRAC 0x%08x)\n", name,
	    ok ? "acknowledged" : "TIMED OUT", info, gpu_rd(gmu, GMU_RPMH_POWER_STATE),
	    gpu_rd(gmu, GMU_SPTPRAC_PWR_CLK_STATUS));
	return ok;
}

static void
gmu_oob_clear(unsigned req)
{
	gpu_wr(gmu, GMU_HOST2GMU_INTR_SET, 1u << (req + 24));
}

/* a6xx_gmu_gfx_rail_on: GX/MX ARC indices of the boot level, then the boot OOB. */
static bool
gpu_gx_rail_on(void)
{
	uint32_t vote = gx_votes[GX_BOOT_LEVEL];

	gpu_wr(gmu, GMU_BOOT_SLUMBER_OPTION, OOB_BOOT_OPTION);
	gpu_wr(gmu, GMU_GX_VOTE_IDX, vote & 0xff);
	gpu_wr(gmu, GMU_MX_VOTE_IDX, (vote >> 8) & 0xff);
	printf("a618: GX rail on at level %u (%u MHz): gfx ARC %u, mx ARC %u\n",
	    GX_BOOT_LEVEL, gx_khz[GX_BOOT_LEVEL] / 1000, vote & 0xff, (vote >> 8) & 0xff);
	return gmu_oob_set(OOB_BOOT_SLUMBER, "boot_slumber (boot)");
}

/* a6xx_sptprac_enable / _disable (legacy GMUs leave SPTPRAC to the CPU). */
static bool
gpu_sptprac(bool on)
{
	next("the shader cores' power %s", on ? "on" : "off");
	if (!on) {
		gpu_wr(cc, GPUCC_GX_GDSCR, gpu_rd(cc, GPUCC_GX_GDSCR) | GX_GDSC_RETAIN_FF);
	}
	gpu_wr(gmu, GMU_GX_SPTPRAC_POWER_CONTROL, on ? SPTPRAC_POWERON_CTRL : SPTPRAC_POWEROFF_CTRL);
	bool ok = on ? gpu_poll(gmu, GMU_SPTPRAC_PWR_CLK_STATUS, SPTPRAC_ON_MASK, SPTPRAC_ON_STATUS, SPTPRAC_TIMEOUT_US) :
	    gpu_poll(gmu, GMU_SPTPRAC_PWR_CLK_STATUS, SPTPRAC_POWEROFF_STATUS, SPTPRAC_POWEROFF_STATUS, SPTPRAC_TIMEOUT_US);
	printf("a618: SPTPRAC power %s: %s (status 0x%08x)\n", on ? "on" : "off",
	    ok ? "ok" : "TIMED OUT", gpu_rd(gmu, GMU_SPTPRAC_PWR_CLK_STATUS));
	return ok;
}

/* a6xx_gmu_notify_slumber (legacy path). */
static void
gpu_gx_slumber(void)
{
	gpu_wr(gmu, GMU_POWER_COUNTER_EN, 0);
	gpu_sptprac(false);
	gpu_wr(gmu, GMU_BOOT_SLUMBER_OPTION, OOB_SLUMBER_OPTION);
	bool ok = gmu_oob_set(OOB_BOOT_SLUMBER, "boot_slumber (slumber)");
	gmu_oob_clear(OOB_BOOT_SLUMBER);
	uint32_t state = gpu_rd(gmu, GMU_RPMH_POWER_STATE);
	printf("a618: slumber %s: RPMH_POWER_STATE 0x%x%s\n", ok ? "acknowledged" : "not acknowledged",
	    state, state == GPU_HW_SLUMBER ? " (slumber)" : " (NOT slumber)");
	gpu_wr(gmu, GMU_AO_AHB_FENCE_CTRL, 0);                  /* put the fence back into allow mode */
}

/* ------------------------------------------------------------------ */
/* Stage 7: CP (SQE + ring) in a GPU SMMU context, PM4 submission      */
/* ------------------------------------------------------------------ */

#define CP_MEMORY_SIZE          0x20000u
#define CP_L1                   0u
#define CP_L2                   0x1000u
#define CP_L3                   0x2000u
#define CP_GPU_VA               0x40000000u
#define RING_OFF                0x04000u
#define RING_SIZE               0x8000u
#define SQE_OFF                 0x0c000u
#define SQE_MAX                 0x8000u
#define SCRATCH_OFF             0x14000u
#define SCRATCH_SIZE            0x4000u
#define RING_VA                 (CP_GPU_VA + 0x00000u)
#define SQE_VA                  (CP_GPU_VA + 0x10000u)
#define SCRATCH_VA              (CP_GPU_VA + 0x20000u)
#define SCRATCH_RPTR            0x000u          /* RPTR shadow (disabled by NO_UPDATE) */
#define SCRATCH_MEMWR           0x100u
#define SCRATCH_TS              0x110u
#define SCRATCH_FENCE           0x200u          /* the last submission done */
#define SCRATCH_TIMES           0x1000u         /* when the core began and ended each of the last TIMES_KEPT submissions */
#define TIMES_KEPT              128u
#define CP_REG_TO_MEM           0x3e
#define CP_RB_CNTL_VALUE        ((1u << 27) | (2u << 8) | 12u)  /* NO_UPDATE, 32 byte blocks, 32 KiB ring */

#define CP_NOP                  16
#define CP_ME_INIT              72
#define CP_MEM_WRITE            61
#define CP_EVENT_WRITE          70
#define CP_SET_SECURE_MODE      102
#define CP_INDIRECT_BUFFER      63
#define PC_CCU_INVALIDATE_DEPTH 24
#define PC_CCU_INVALIDATE_COLOR 25
#define CACHE_FLUSH_TS          4
#define CP_EVENT_WRITE_IRQ      0x80000000u

static vm_offset_t cp_memory;
static uint64_t cp_memory_pa;
static unsigned ring_wptr;      /* dwords */

static uint32_t
pm4_parity(uint32_t v)
{
	return (0x9669u >> (0xfu & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1u;
}

static uint32_t
pkt7(unsigned opcode, unsigned cnt)
{
	return 0x70000000u | cnt | (pm4_parity(cnt) << 15) | ((opcode & 0x7fu) << 16) | (pm4_parity(opcode) << 23);
}

static void
ring_emit(uint32_t v)
{
	*(volatile uint32_t *)(cp_memory + RING_OFF + 4u * ring_wptr) = v;
	ring_wptr = (ring_wptr + 1) % (RING_SIZE / 4);
}

/* a6xx_flush: make the packets visible, then move WPTR. */
static void
ring_flush(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	gpu_w(A6XX_CP_RB_WPTR, ring_wptr);
}

static bool
ring_wait_idle(const char *what)
{
	for (unsigned i = 0; i < 100000; i++) {
		if (gpu_r(A6XX_CP_RB_RPTR) == ring_wptr) {
			printf("a618: CP %s: ring idle (RPTR=WPTR=%u) RBBM_STATUS 0x%08x\n", what, ring_wptr, gpu_r(A6XX_RBBM_STATUS));
			return true;
		}
		delay(1);
	}
	printf("a618: CP %s: ring did NOT drain: RPTR %u WPTR %u RBBM_STATUS 0x%08x CP_STATUS_1 0x%08x HW_FAULT 0x%08x CP_IRQ 0x%08x PROTECT 0x%08x RBBM_IRQ 0x%08x\n",
	    what, gpu_r(A6XX_CP_RB_RPTR), ring_wptr, gpu_r(A6XX_RBBM_STATUS), gpu_r(A6XX_CP_STATUS_1),
	    gpu_r(A6XX_CP_HW_FAULT), gpu_r(A6XX_CP_INTERRUPT_STATUS), gpu_r(A6XX_CP_PROTECT_STATUS),
	    gpu_r(A6XX_RBBM_INT_0_STATUS));
	gpu_smmu_cb_faults(CP_CB);
	gpu_smmu_faults();
	return false;
}

static void
cp_map_buffer(uint32_t va, uint32_t off, uint32_t size, bool readonly)
{
	for (uint32_t d = 0; d < size; d += 0x1000) {
		uint32_t idx = ((va + d) >> 12) & 0x1ff;
		uint64_t pte = (cp_memory_pa + off + d) | PTE_PAGE_NC | (readonly ? PTE_RDONLY : 0);
		pte_wr(cp_memory, CP_L3 + 8 * idx, pte);
	}
}

/* Software walk of the CP tables (the DT disables ATOS, so hardware translation cannot be probed). */
static bool
cp_walk(uint32_t va, uint64_t *pa, bool *ro)
{
	uint32_t offset = CP_L1;
	static const unsigned shifts[] = { 30, 21, 12 };

	for (unsigned level = 0; level < 3; level++) {
		uint64_t pte = *(volatile uint64_t *)(cp_memory + offset + 8 * ((va >> shifts[level]) & 0x1ff));
		if ((pte & 3) != PTE_TABLE) {
			return false;
		}
		if (level == 2) {
			if (!(pte & (1ull << 10))) {
				return false;
			}
			*pa = (pte & PA_MASK) | (va & 0xfff);
			*ro = !!(pte & PTE_RDONLY);
			return true;
		}
		uint64_t table = pte & PA_MASK;
		if (table < cp_memory_pa || table - cp_memory_pa > CP_MEMORY_SIZE - 0x1000) {
			return false;
		}
		offset = (uint32_t)(table - cp_memory_pa);
	}
	return false;
}

static bool
cp_check_tables(void)
{
	static const struct { uint32_t va, off, size; bool ro; } bufs[] = {
		{ RING_VA, RING_OFF, RING_SIZE, false }, { SQE_VA, SQE_OFF, SQE_MAX, true },
		{ SCRATCH_VA, SCRATCH_OFF, SCRATCH_SIZE, false },
	};
	static const uint32_t holes[] = { 0, CP_GPU_VA - 0x1000, RING_VA + RING_SIZE, SQE_VA + SQE_MAX, SCRATCH_VA + SCRATCH_SIZE, 0xfffff000u };
	unsigned pages = 0;
	uint64_t pa;
	bool ro;

	for (unsigned i = 0; i < 3; i++) {
		for (uint32_t d = 0; d < bufs[i].size; d += 0x1000) {
			if (!cp_walk(bufs[i].va + d, &pa, &ro) || pa != cp_memory_pa + bufs[i].off + d || ro != bufs[i].ro) {
				return false;
			}
			pages++;
		}
	}
	for (unsigned i = 0; i < sizeof(holes) / sizeof(holes[0]); i++) {
		if (cp_walk(holes[i], &pa, &ro)) {
			return false;
		}
	}
	printf("a618: CP software walk: %u pages mapped, read-only SQE, %u unmapped guards verified\n",
	    pages, (unsigned)(sizeof(holes) / sizeof(holes[0])));
	return true;
}

/* Linux a6xx_ucode_check_version for a630: patched (low nibble 0xa) or >= 1.90. */
static void
cp_sqe_check(const uint8_t *fw, size_t size)
{
	uint32_t w0 = (uint32_t)fw[4] | ((uint32_t)fw[5] << 8) | ((uint32_t)fw[6] << 16) | ((uint32_t)fw[7] << 24);
	uint32_t w2 = (uint32_t)fw[12] | ((uint32_t)fw[13] << 8) | ((uint32_t)fw[14] << 16) | ((uint32_t)fw[15] << 24);
	bool ok = (((w0 & 0xf) == 0xa) && (w2 & 0xf) >= 1) || (w0 & 0xfff) >= 0x190;
	printf("a618: CP SQE %lu bytes (+4 byte header), version word 0x%08x patch word 0x%08x%s\n",
	    (unsigned long)(size - 4), w0, w2, ok ? "" : " (older than Linux requires: no CP_WHERE_AM_I, not used here)");
}

/* SQE firmware, tables, ring and scratch in one WCOMB block; SMMU CB1 + SMR2 route stream ID 0. */
static bool
gpu_cp_memory(void)
{
	size_t size = 0;
	const uint8_t *fw = fw_get("a630_sqe.fw", &size);

	if (fw == NULL || size < 20 || size - 4 > SQE_MAX || (size & 3)) {
		printf("a618: CP: a630_sqe.fw missing or invalid\n");
		return false;
	}
	cp_sqe_check(fw, size);
	if (!smmu_map()) {
		return false;
	}
	vm_offset_t smmu = smmu_base;
	vm_offset_t cb = smmu + SMMU_CB(CP_CB);
	unsigned nsmr = gpu_rd(smmu, SMMU_IDR0) & 0xff;
	if (nsmr < 3 || (gpu_rd(smmu, SMMU_SMR(CP_SMR)) & SMR_VALID) ||
	    gpu_rd(cb, SMMU_CB_SCTLR) || gpu_rd(cb, SMMU_CB_TTBR0) || gpu_rd(cb, SMMU_CB_TTBR0 + 4)) {
		printf("a618: CP: SMMU CB%u / SMR%u unavailable\n", CP_CB, CP_SMR);
		return false;
	}
	for (unsigned i = 0; i < nsmr; i++) {
		uint32_t smr = gpu_rd(smmu, SMMU_SMR(i)), mask = (smr >> 16) & 0x7fff, sid = smr & 0x7fff;
		if ((smr & SMR_VALID) && !(sid & ~mask)) {
			printf("a618: CP: stream ID 0 already owned by SMR%u\n", i);
			return false;
		}
	}
	if (!cp_memory && !dma_alloc(CP_MEMORY_SIZE, &cp_memory, &cp_memory_pa)) {
		cp_memory = 0;
		return false;
	}
	/* The first four bytes of a630_sqe.fw are a header: Linux loads from byte 4. */
	memcpy((void *)(cp_memory + SQE_OFF), fw + 4, size - 4);
	bool same = memcmp((const void *)(cp_memory + SQE_OFF), fw + 4, size - 4) == 0;
	if (!same) {
		return false;
	}
	pte_wr(cp_memory, CP_L1 + 8 * (CP_GPU_VA >> 30), (cp_memory_pa + CP_L2) | PTE_TABLE);
	pte_wr(cp_memory, CP_L2, (cp_memory_pa + CP_L3) | PTE_TABLE);
	cp_map_buffer(RING_VA, RING_OFF, RING_SIZE, false);
	cp_map_buffer(SQE_VA, SQE_OFF, SQE_MAX, true);
	cp_map_buffer(SCRATCH_VA, SCRATCH_OFF, SCRATCH_SIZE, false);
	if (!cp_check_tables()) {
		printf("a618: CP software walk failed\n");
		return false;
	}
	dma_sync((const void *)cp_memory, CP_MEMORY_SIZE);
	printf("a618: CP memory at 0x%llx: ring VA 0x%x, SQE VA 0x%x, scratch VA 0x%x\n",
	    cp_memory_pa, RING_VA, SQE_VA, SCRATCH_VA);
	if (!smmu_impl_init() || !smmu_context_bank(CP_CB, CP_ASID, cp_memory_pa + CP_L1)) {
		return false;
	}
	/* gfx3d_user, stream ID 0: exact SMR (mask 0). */
	bool routed = smmu_write_sme(CP_SMR, S2CR_TRANS_CB(CP_CB), SMR_VALID, "CP user SID0");
	gpu_wr(smmu, SMMU_TLBIALLNSNH, 0);
	if (!smmu_sync(smmu, SMMU_sTLBGSYNC, SMMU_sTLBGSTATUS) || !routed || gpu_rd(smmu, SMMU_sGFSR) ||
	    (gpu_rd(cb, SMMU_CB_FSR) & 0xc00001feu)) {
		printf("a618: CP context/stream setup failed\n");
		return false;
	}
	printf("a618: CP memory setup complete: CB%u ASID%u SID0 SMR%u\n", CP_CB, CP_ASID, CP_SMR);
	return true;
}

/*
 * The registers a program's command buffer may not write (or read): Linux's a630_protect, which the 618 has too. Without
 * them a program could reach a secure register, and TrustZone restarts the phone for that.
 */
#define CP_PROTECT_CNTL         0x084f
#define CP_PROTECT(n)           (0x0850 + (n))
#define RDONLY(reg, len)        ((((uint32_t)(len) & 0x3fff) << 18) | ((reg) & 0x3ffff))
#define NORDWR(reg, len)        (1u << 31 | RDONLY(reg, len))

static void
gpu_cp_protect(void)
{
	static const uint32_t protect[32] = {
		RDONLY(0x00000, 0x04ff), RDONLY(0x00501, 0x0005), RDONLY(0x0050b, 0x02f4), NORDWR(0x0050e, 0x0000),
		NORDWR(0x00510, 0x0000), NORDWR(0x00534, 0x0000), NORDWR(0x00800, 0x0082), NORDWR(0x008a0, 0x0008),
		NORDWR(0x008ab, 0x0024), RDONLY(0x008de, 0x00ae), NORDWR(0x00900, 0x004d), NORDWR(0x0098d, 0x0272),
		NORDWR(0x00e00, 0x0001), NORDWR(0x00e03, 0x000c), NORDWR(0x03c00, 0x00c3), RDONLY(0x03cc4, 0x1fff),
		NORDWR(0x08630, 0x01cf), NORDWR(0x08e00, 0x0000), NORDWR(0x08e08, 0x0000), NORDWR(0x08e50, 0x001f),
		NORDWR(0x09624, 0x01db), NORDWR(0x09e70, 0x0001), NORDWR(0x09e78, 0x0187), NORDWR(0x0a630, 0x01cf),
		NORDWR(0x0ae02, 0x0000), NORDWR(0x0ae50, 0x032f), NORDWR(0x0b604, 0x0000), NORDWR(0x0be02, 0x0001),
		NORDWR(0x0be20, 0x17df), NORDWR(0x0f000, 0x0bff), RDONLY(0x0fc00, 0x1fff),
		NORDWR(0x11c00, 0x0000),        /* (the last: to the end) */
	};

	gpu_w(CP_PROTECT_CNTL, 1u << 3 | 1u << 1 | 1u << 0);
	for (unsigned i = 0; i < 32; i++) {
		gpu_w(CP_PROTECT(i), protect[i]);
	}
}

/* AHB fence into allow mode (a6xx_gmu_notify_slumber and the OOB do the same). */
static bool
gpu_ahb_allow(void)
{
	uint32_t before = gpu_rd(gmu, GMU_AO_AHB_FENCE_CTRL);
	printf("a618: AHB fence ctrl %#x range0 %#x range1 %#x dropped-status %#x\n", before,
	    gpu_rd(gmu, GMU_AHB_FENCE_RANGE_0), gpu_rd(gmu, GMU_AHB_FENCE_RANGE_1), gpu_rd(gmu, GMU_AHB_FENCE_STATUS));
	if (before) {
		gpu_wr(gmu, GMU_AO_AHB_FENCE_CTRL, 0);
	}
	bool allow = gpu_poll(gmu, GMU_AO_AHB_FENCE_CTRL, 0xffffffffu, 0, 1000);
	printf("a618: AHB fence %s (ctrl %#x)\n", allow ? "ALLOW" : "NOT allow", gpu_rd(gmu, GMU_AO_AHB_FENCE_CTRL));
	return allow;
}

static void
cp_status(const char *when)
{
	printf("a618: CP %s: SQE_CNTL %#x RPTR %u WPTR %u HW_FAULT %#x CP_IRQ %#x PROTECT %#x CP_STATUS_1 %#x RBBM_STATUS %#x RBBM_IRQ %#x\n",
	    when, gpu_r(A6XX_CP_SQE_CNTL), gpu_r(A6XX_CP_RB_RPTR), gpu_r(A6XX_CP_RB_WPTR), gpu_r(A6XX_CP_HW_FAULT),
	    gpu_r(A6XX_CP_INTERRUPT_STATUS), gpu_r(A6XX_CP_PROTECT_STATUS), gpu_r(A6XX_CP_STATUS_1),
	    gpu_r(A6XX_RBBM_STATUS), gpu_r(A6XX_RBBM_INT_0_STATUS));
}

/*
 * The Linux hw_init subset a NOP test needs: no clock gating, no CP protect,
 * no UBWC and no RBBM_SECVID writes (secure registers, nothing here needs
 * them). The 618 has the GBIF, unlike the 630; gmem is 512 KiB.
 */
static bool
gpu_cp_hw_init(void)
{
	static const uint32_t addr_mode[] = {
		A6XX_CP_ADDR_MODE_CNTL, A6XX_VSC_ADDR_MODE_CNTL, A6XX_GRAS_ADDR_MODE_CNTL, A6XX_RB_ADDR_MODE_CNTL,
		A6XX_PC_ADDR_MODE_CNTL, A6XX_HLSQ_ADDR_MODE_CNTL, A6XX_VFD_ADDR_MODE_CNTL, A6XX_VPC_ADDR_MODE_CNTL,
		A6XX_UCHE_ADDR_MODE_CNTL, A6XX_SP_ADDR_MODE_CNTL, A6XX_TPL1_ADDR_MODE_CNTL,
	};

	if (!gpu_ahb_allow()) {
		return false;
	}
	next("the 3D core's registers");
	/* SP clock enable: the GMU keeps it on after SPTPRAC power-up (A618 saw it already set). */
	uint32_t sp = gpu_rd(gmu, GMU_GX_SPTPRAC_CLOCK_CONTROL);
	if (!(sp & 1u)) {
		gpu_wr(gmu, GMU_GX_SPTPRAC_CLOCK_CONTROL, sp | 1u);
	}
	printf("a618: SP clock control %#x -> %#x\n", sp, gpu_rd(gmu, GMU_GX_SPTPRAC_CLOCK_CONTROL));
	cp_status("before configuration");
	if (gpu_r(A6XX_CP_SQE_CNTL) || gpu_r(A6XX_CP_HW_FAULT) || gpu_r(A6XX_CP_INTERRUPT_STATUS) ||
	    gpu_r(A6XX_CP_RB_RPTR) || gpu_r(A6XX_CP_RB_WPTR)) {
		printf("a618: CP has inherited state or faults; configuration stopped\n");
		return false;
	}
	gpu_w(A6XX_GBIF_HALT, 0);
	(void)gpu_r(A6XX_GBIF_HALT);
	gpu_w(A6XX_RBBM_GBIF_HALT, 0);
	(void)gpu_r(A6XX_RBBM_GBIF_HALT);
	for (unsigned i = 0; i < sizeof(addr_mode) / sizeof(addr_mode[0]); i++) {
		gpu_w(addr_mode[i], 1);                 /* 64 bit addressing for all blocks */
	}
	gpu_w(A6XX_RBBM_VBIF_CLIENT_QOS_CNTL, 3);
	gpu_w(A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffffu);
	gpu_w64(A6XX_UCHE_WRITE_RANGE_MAX, 0x0001ffffffffffc0ull);
	gpu_w64(A6XX_UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	gpu_w64(A6XX_UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	gpu_w64(A6XX_UCHE_GMEM_RANGE_MIN, 0x100000);
	gpu_w64(A6XX_UCHE_GMEM_RANGE_MAX, 0x100000 + 0x80000 - 1);
	gpu_w(A6XX_UCHE_FILTER_CNTL, 0x804);
	gpu_w(A6XX_UCHE_CACHE_WAYS, 0x4);
	gpu_w(A6XX_CP_ROQ_THRESHOLDS_2, 0x010000c0);
	gpu_w(A6XX_CP_ROQ_THRESHOLDS_1, 0x8040362c);
	gpu_w(A6XX_CP_MEM_POOL_SIZE, 128);
	gpu_w(A6XX_PC_DBG_ECO_CNTL, 0x00180000);
	gpu_w(A6XX_CP_AHB_CNTL, 1);
	gpu_w(A6XX_RBBM_INTERFACE_HANG_INT_CNTL, (1u << 30) | 0x1fffff);
	gpu_w(A6XX_UCHE_CLIENT_PF, (1u << 7) | 1);
	/* dt: qcom,highest-bank-bit 14 (the field counts from 13), qcom,ubwc-mode 2, 32-byte accesses */
	gpu_w(0x8e08, 1u << 1);         /* RB_NC_MODE_CNTL */
	gpu_w(0xb604, 1u << 1);         /* TPL1_NC_MODE_CNTL */
	gpu_w(0xae02, 1u << 1);         /* SP_NC_MODE_CNTL */
	gpu_w(0x0e01, 1u << 21);        /* UCHE_MODE_CNTL */
	gpu_cp_protect();
	/* Ring and SQE; RBBM_INT_0_MASK stays 0: completion is polled. */
	gpu_w64(A6XX_CP_SQE_INSTR_BASE, SQE_VA);
	gpu_w64(A6XX_CP_RB_BASE, RING_VA);
	gpu_w(A6XX_CP_RB_CNTL, CP_RB_CNTL_VALUE);
	gpu_w64(A6XX_CP_RB_RPTR_ADDR, SCRATCH_VA + SCRATCH_RPTR);
	if (gpu_r(A6XX_CP_RB_CNTL) != CP_RB_CNTL_VALUE || gpu_r(A6XX_CP_SQE_INSTR_BASE) != SQE_VA ||
	    gpu_r(A6XX_CP_RB_BASE) != RING_VA || gpu_r(A6XX_CP_ROQ_THRESHOLDS_2) != 0x010000c0) {
		printf("a618: CP configuration readback mismatch\n");
		cp_status("after configuration");
		return false;
	}
	cp_status("configured");
	return true;
}

static bool
gpu_cp_start(void)
{
	ring_wptr = 0;
	next("start the command processor");
	gpu_w(A6XX_CP_SQE_CNTL, 1);                     /* enable the SQE: starts the CP engine */
	cp_status("SQE enabled");
	/* a6xx_cp_init */
	ring_emit(pkt7(CP_ME_INIT, 8));
	ring_emit(0x0000002f);
	ring_emit(0x00000003);          /* multiple hardware contexts */
	ring_emit(0x20000000);          /* error detection */
	ring_emit(0);
	ring_emit(0);
	ring_emit(0);
	ring_emit(0);
	ring_emit(0);
	ring_flush();
	return ring_wait_idle("CP_ME_INIT");
}

static bool
gpu_cp_nop_test(void)
{
	volatile uint32_t *memwr = (volatile uint32_t *)(cp_memory + SCRATCH_OFF + SCRATCH_MEMWR);
	volatile uint32_t *ts = (volatile uint32_t *)(cp_memory + SCRATCH_OFF + SCRATCH_TS);
	const uint32_t memval = 0x5ee70001u, seq = 0x600d0001u;

	*memwr = 0;
	*ts = 0;
	dma_sync((const void *)(cp_memory + SCRATCH_OFF), 0x200);
	ring_emit(pkt7(CP_NOP, 1));
	ring_emit(0);
	ring_emit(pkt7(CP_MEM_WRITE, 3));
	ring_emit((uint32_t)(SCRATCH_VA + SCRATCH_MEMWR));
	ring_emit(0);
	ring_emit(memval);
	/* The a6xx_submit tail: CACHE_FLUSH_TS writes the sequence number to memory. */
	ring_emit(pkt7(CP_EVENT_WRITE, 4));
	ring_emit(CACHE_FLUSH_TS | CP_EVENT_WRITE_IRQ);
	ring_emit((uint32_t)(SCRATCH_VA + SCRATCH_TS));
	ring_emit(0);
	ring_emit(seq);
	ring_flush();
	bool idle = ring_wait_idle("NOP submission");
	for (unsigned i = 0; i < 50000 && (*memwr != memval || *ts != seq); i++) {
		dma_sync((const void *)(cp_memory + SCRATCH_OFF), 0x200);
		delay(1);
	}
	uint32_t irq = gpu_r(A6XX_RBBM_INT_0_STATUS);
	printf("a618: CP NOP test: CP_MEM_WRITE read back 0x%08x (want 0x%08x), CACHE_FLUSH_TS timestamp 0x%08x (want 0x%08x), RBBM_INT_0_STATUS 0x%08x\n",
	    *memwr, memval, *ts, seq, irq);
	if (irq) {
		gpu_w(A6XX_RBBM_INT_CLEAR_CMD, irq & 0x00ffffffu);
	}
	cp_status("after NOP submission");
	if (idle && *memwr == memval && *ts == seq) {
		printf("a618: CP NOP test PASSED: the CP fetched, executed and wrote back through the GPU SMMU\n");
		return true;
	}
	printf("a618: CP NOP test FAILED (%s)\n", !idle ? "ring did not drain" : "ring drained but memory not updated");
	return false;
}

/* ------------------------------------------------------------------ */
/* The window with GX on: report, zap, CP                              */
/* ------------------------------------------------------------------ */

static bool gpu_keep_up(void);

/*
 * _adreno_start's OOB around the first GPU register access: oob_gpu turns GX
 * on; read the GX domain and the GPU core, optionally run the zap and CP
 * tests, then clear oob_gpu and the boot OOB, and send the GPU to slumber.
 * Returns false when a secure operation did not quiesce: GX and the GMU are
 * then left as they are until reset.
 */
static bool
gpu_gx_test(int mode)
{
	uint32_t gx_gdscr = 0;

	if (gmu_oob_set(OOB_GPU, "gpu")) {
		(void)gpu_report(&gx_gdscr);
		gpu_report_gmu(gx_gdscr);
		bool gx = gx_is_on(gx_gdscr) && gpu_regs;
		bool cp_ok = false;
		if (mode >= 7 && gx) {
			cp_ok = gpu_cp_hw_init() && gpu_cp_start();
			if (!cp_ok) {
				printf("a618: CP bring-up stopped before the zap shader\n");
			}
		}
		if (mode >= 6 && gx && (mode < 7 || cp_ok)) {
			if (!zap_load()) {
				printf("a618: zap load failed\n");
			} else if (mode >= 7) {
				/* CP_SET_SECURE_MODE 0 leaves secure mode: the CP runs the zap shader */
				ring_emit(pkt7(CP_SET_SECURE_MODE, 1));
				ring_emit(0);
				ring_flush();
				if (ring_wait_idle("CP_SET_SECURE_MODE 0") && gpu_cp_nop_test() && mode >= 8 && gpu_keep_up()) {
					return true;
				}
			}
			if (!zap_shutdown() && zap_running()) {
				printf("a618: zap operation not quiesced; retaining GX/GMU until reset\n");
				return false;
			}
		}
	}
	gmu_oob_clear(OOB_GPU);
	gmu_oob_clear(OOB_BOOT_SLUMBER);
	gpu_gx_slumber();
	(void)gpu_report(&gx_gdscr);
	return true;
}

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

static void
gpu_gmu_reset(void)
{
	gpu_wr(gmu, GMU_CM3_SYSRESET, 1);
	delay(10);
	gpu_gmu_state("reset again");
}

/* The contexts and the streams given back: the tables are this kernel's memory, and the next one finds none of ours. */
static void
smmu_release(void)
{
	for (unsigned i = 0; i < 3; i++) {
		gpu_wr(smmu_base, SMMU_SMR(i), 0);
	}
	for (unsigned cb = 0; cb < 2; cb++) {
		vm_offset_t b = smmu_base + SMMU_CB(cb);

		gpu_wr(b, SMMU_CB_SCTLR, 0);
		gpu_wr(b, SMMU_CB_TTBR0, 0);
		gpu_wr(b, SMMU_CB_TTBR0 + 4, 0);
	}
	gpu_wr(smmu_base, SMMU_TLBIALLNSNH, 0);
	(void)smmu_sync(smmu_base, SMMU_sTLBGSYNC, SMMU_sTLBGSTATUS);
}

/* ------------------------------------------------------------------ */
/* Stage 8: the GPU kept on, for BoardGPU.cpp                           */
/* ------------------------------------------------------------------ */

/*
 * The buffers of programs are in the command processor's own context (1), from 2 GB to 4 GB; its ring, microcode and
 * scratch memory are below. Pages of 4 KB, the tables taken as they are needed from one block. They are never given back,
 * so there are as many as the whole range can take: one for each 2 MB, and the two above them (4 MB). With 512 of them they
 * ran out after twelve minutes of use, addresses being given all over the range, and what was then not mapped was not drawn.
 * Whoever calls holds BoardGPU.cpp's lock. After Bergamota's stage 8 (patches 0181 and 0185).
 */
#define CLIENT_START            0x80000000ull
#define CLIENT_SIZE             0x80000000ull
#define TABLES                  ((uint32_t)(CLIENT_SIZE >> 21) + (uint32_t)(CLIENT_SIZE >> 30))

bool a618_kept, a618_ours;
static bool a618_lost;
static uint32_t a618_fence, a618_level = 3;
static vm_offset_t tables;
static uint64_t tables_pa;
static uint32_t tables_used;
extern void darwin_gpu_addresses(uint64_t start, uint64_t size);        /* adreno.c: what darwin_gpu_address() gives from */
extern void DarwinGPUStart(void);                                       /* iokit/Kernel/BoardGPU.cpp */

/* The table an entry points to; made if there is none and it is asked for. */
static vm_offset_t
table_of(vm_offset_t entry, bool make)
{
	uint64_t e = *(volatile uint64_t *)entry;

	if ((e & 3) != PTE_TABLE) {
		if (!make || tables_used == TABLES) {
			return 0;
		}
		e = (tables_pa + 0x1000ull * tables_used++) | PTE_TABLE;
		pte_wr(entry, 0, e);
	}
	return tables + (vm_offset_t)((e & PA_MASK) - tables_pa);
}

static vm_offset_t
client_entry(uint64_t address, bool make)
{
	vm_offset_t table;

	if (address < CLIENT_START || address >= CLIENT_START + CLIENT_SIZE ||
	    (table = table_of(cp_memory + CP_L1 + 8 * (address >> 30 & 3), make)) == 0 ||
	    (table = table_of(table + 8 * (address >> 21 & 0x1ff), make)) == 0) {
		return 0;
	}
	return table + 8 * (address >> 12 & 0x1ff);
}

bool
a618_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	vm_offset_t entry = (address & 0xfff) || (phys & ~PA_MASK) ? 0 : client_entry(address, true);

	if (entry == 0) {
		printf("a618: %#llx is not mapped to %#llx (%u of %u tables used)\n", address, phys, tables_used, TABLES);
		return false;
	}
	*(volatile uint64_t *)entry = phys | PTE_PAGE_NC | (read_only ? PTE_RDONLY : 0);
	return true;
}

static bool
client_forget(void)
{
	vm_offset_t b = smmu_base + SMMU_CB(CP_CB);

	darwin_barrier();
	gpu_wr(b, SMMU_CB_TLBIALL, 0);
	return smmu_sync(b, SMMU_CB_TLBSYNC, SMMU_CB_TLBSTATUS);
}

void
a618_gpu_mapped(void)
{
	if (a618_kept) {
		(void)client_forget();
	}
}

bool
a618_gpu_unmap(uint64_t address, uint64_t size)
{
	for (uint64_t offset = 0; offset < size; offset += 0x1000) {
		vm_offset_t entry = client_entry(address + offset, false);

		if (entry != 0) {
			*(volatile uint64_t *)entry = 0;
		}
	}
	return !a618_kept || client_forget();
}

bool
a618_gpu_done(uint32_t fence)
{
	uint32_t done = *(volatile uint32_t *)(cp_memory + SCRATCH_OFF + SCRATCH_FENCE);

	__asm__ volatile ("dmb oshld" ::: "memory");
	return (int32_t)(done - fence) >= 0;
}

/* the last submission the core has finished */
uint32_t
a618_gpu_reached(void)
{
	uint32_t done = *(volatile uint32_t *)(cp_memory + SCRATCH_OFF + SCRATCH_FENCE);

	__asm__ volatile ("dmb oshld" ::: "memory");
	return done;
}

uint32_t
a618_gpu_last(void)
{
	return a618_fence;
}

void
a618_gpu_report(const char *why)
{
	if (!a618_kept) {
		return;
	}
	printf("a618: %s: submission %u is the last, the core has done %u; ring read %u written %u; status %#x, command processor "
	    "%#x, fault %#x, interrupts %#x, protection %#x, core interrupts %#x\n", why, a618_fence,
	    *(volatile uint32_t *)(cp_memory + SCRATCH_OFF + SCRATCH_FENCE), gpu_r(A6XX_CP_RB_RPTR), ring_wptr,
	    gpu_r(A6XX_RBBM_STATUS), gpu_r(A6XX_CP_STATUS_1), gpu_r(A6XX_CP_HW_FAULT), gpu_r(A6XX_CP_INTERRUPT_STATUS),
	    gpu_r(A6XX_CP_PROTECT_STATUS), gpu_r(A6XX_RBBM_INT_0_STATUS));
	printf("a618:   first command buffer at %#x%08x, %u words to go; second at %#x%08x, %u to go\n", gpu_r(0x0929), gpu_r(0x0928),
	    gpu_r(0x092a), gpu_r(0x092c), gpu_r(0x092b), gpu_r(0x092d));
	gpu_smmu_cb_faults(CP_CB);
}

/* The core was given an address nothing is mapped at: it does not go on from that. */
static bool
client_faulted(void)
{
	vm_offset_t b = smmu_base + SMMU_CB(CP_CB);
	uint32_t status = gpu_rd(b, SMMU_CB_FSR);

	if (status == 0) {
		return false;
	}
	if ((status & 0xc00001feu) != 0) {
		a618_gpu_report("THE SMMU REFUSED THE CORE AN ADDRESS");
		a618_lost = true;
	}
	gpu_wr(b, SMMU_CB_FSR, status);         /* (bit 10 alone only tells the format of the syndrome) */
	return a618_lost;
}

/* The core writes down what its always-on counter (19.2 MHz) says: at one end of submission a618_fence. */
static void
ring_time(uint32_t end)
{
	ring_emit(pkt7(CP_REG_TO_MEM, 3));
	ring_emit(A6XX_CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30);     /* two words, a 64-bit register */
	ring_emit((uint32_t)(SCRATCH_VA + SCRATCH_TIMES + 16 * (a618_fence % TIMES_KEPT) + 8 * end));
	ring_emit(0);
}

/* The microseconds the core spent on submission `fence`; 0: not finished, or too long ago. */
uint32_t
a618_gpu_took(uint32_t fence)
{
	volatile uint64_t *times = (volatile uint64_t *)(cp_memory + SCRATCH_OFF + SCRATCH_TIMES);
	uint64_t began, ended;

	if (fence == 0 || !a618_gpu_done(fence) || a618_fence - fence >= TIMES_KEPT - 1) {
		return 0;
	}
	began = times[2 * (fence % TIMES_KEPT)];
	ended = times[2 * (fence % TIMES_KEPT) + 1];
	return ended > began && ended - began < 19200000ull * 10 ? (uint32_t)((ended - began) * 10 / 192) : 0;
}

uint32_t
a618_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted, room = 0;

	if (!a618_kept || a618_lost || count > RING_SIZE / 4 / 8 || client_faulted()) {
		return 0;
	}
	wanted = 24 + 4 * count;
	for (unsigned i = 0; i < 20000; i++) {
		room = (gpu_r(A6XX_CP_RB_RPTR) + RING_SIZE / 4 - ring_wptr - 1) % (RING_SIZE / 4);
		if (room >= wanted) {
			break;
		}
		delay(100);
	}
	if (room < wanted) {
		return 0;
	}
	if (++a618_fence == 0) {
		a618_fence = 1;
	}
	ring_time(0);
	ring_emit(pkt7(CP_EVENT_WRITE, 1));
	ring_emit(PC_CCU_INVALIDATE_DEPTH);
	ring_emit(pkt7(CP_EVENT_WRITE, 1));
	ring_emit(PC_CCU_INVALIDATE_COLOR);
	for (uint32_t i = 0; i < count; i++) {
		ring_emit(pkt7(CP_INDIRECT_BUFFER, 3));
		ring_emit((uint32_t)addresses[i]);
		ring_emit((uint32_t)(addresses[i] >> 32));
		ring_emit(words[i]);
	}
	ring_time(1);
	ring_emit(pkt7(CP_EVENT_WRITE, 4));
	ring_emit(CACHE_FLUSH_TS);
	ring_emit((uint32_t)(SCRATCH_VA + SCRATCH_FENCE));
	ring_emit(0);
	ring_emit(a618_fence);
	ring_flush();
	return a618_fence;
}

void
a618_gpu_ib(uint64_t ib[2])
{
	ib[0] = ib[1] = 0;
	if (a618_kept) {
		ib[0] = gpu_r(0x092a) != 0 ? (uint64_t)gpu_r(0x0929) << 32 | gpu_r(0x0928) : 0;
		ib[1] = gpu_r(0x092d) != 0 ? (uint64_t)gpu_r(0x092c) << 32 | gpu_r(0x092b) : 0;
	}
}

uint32_t
a618_gpu_mhz(void)
{
	return a618_kept ? gpu_levels[a618_level].mhz : 0;
}

/* The answers to msm's GET_PARAM; the numbers are msm_drm.h's. */
bool
a618_gpu_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01: *value = 618; return true;                   /* GPU_ID */
	case 0x02: *value = 512 * 1024; return true;            /* GMEM_SIZE */
	case 0x03: *value = 0x06010800; return true;            /* CHIP_ID */
	case 0x04: *value = gpu_levels[a618_level].mhz * 1000000ull; return true;       /* MAX_FREQ */
	case 0x05: *value = mach_absolute_time(); return true;  /* TIMESTAMP */
	case 0x06: *value = 0x100000; return true;              /* GMEM_BASE */
	case 0x07: *value = 1; return true;                     /* PRIORITIES */
	case 0x08:                                              /* PP_PGTABLE */
	case 0x09:                                              /* FAULTS */
	case 0x0a:                                              /* SUSPENDS */
	case 0x11: *value = 0; return true;                     /* RAYTRACING */
	case 0x10: *value = 14; return true;                    /* HIGHEST_BANK_BIT */
	case 0x12: *value = 6; return true;                     /* UBWC_SWIZZLE */
	case 0x13: *value = 0; return true;                     /* MACROTILE_MODE */
	default: return false;                                  /* (VA_START and VA_SIZE: the kernel gives the addresses) */
	}
}

/* A speed of the table the GMU was given: a6xx_gmu_set_freq()'s way with a GMU of the first protocol. */
static bool
gpu_speed(uint32_t level)
{
	uint32_t answer;

	gpu_wr(gmu, GMU_DCVS_ACK_OPTION, 0);
	gpu_wr(gmu, GMU_DCVS_PERF_SETTING, 3u << 28 | level);
	gpu_wr(gmu, GMU_DCVS_BW_SETTING, 0xff);
	if (!gmu_oob_set(7, "another speed")) {
		gmu_oob_clear(7);
		return false;
	}
	gmu_oob_clear(7);
	answer = gpu_rd(gmu, GMU_DCVS_RETURN);
	printf("a618: speed %u, %u MHz: %s (%#x)\n", level, gpu_levels[level].mhz, answer == 0 ? "taken" : "REFUSED", answer);
	return answer == 0;
}

/* What a program does, done once from here: a buffer mapped, a command buffer in it run, what it wrote read. */
static bool
client_test(void)
{
	const uint64_t at = CLIENT_START + 0x12345000;
	const uint32_t first = a618_fence + 1;
	volatile uint32_t *words;
	vm_offset_t memory;
	uint64_t phys;
	uint32_t length = 4;
	bool good;

	if (!dma_alloc(PAGE_SIZE, &memory, &phys) || !a618_gpu_map(at, phys, false)) {
		return false;
	}
	a618_gpu_mapped();
	words = (volatile uint32_t *)memory;
	words[0] = pkt7(CP_MEM_WRITE, 3);
	words[1] = (uint32_t)at + 0x800;
	words[2] = 0;
	words[3] = 0x618c0de5;
	words[0x200] = 0;
	darwin_barrier();
	good = a618_gpu_submit(&at, &length, 1) == first;
	for (unsigned i = 0; good && i < 100000 && !a618_gpu_done(first); i++) {
		delay(1);
	}
	good = good && a618_gpu_done(first) && words[0x200] == 0x618c0de5;
	printf("a618: a program's way, tried from here: %s (%#x)\n", good ? "WORKS" : "FAILED", words[0x200]);
	if (!good) {
		a618_gpu_report("the test failed");
	}
	return a618_gpu_unmap(at, 0x1000) && good;
}

/* With the tests passed, GX on and held (OOB_GPU): what Linux does after the queues' start, and the addresses made ready. */
static bool
gpu_keep_up(void)
{
	if (!dma_alloc(TABLES * 0x1000u, &tables, &tables_pa)) {
		return false;
	}
	gmu_oob_clear(OOB_BOOT_SLUMBER);
	gpu_wr(gmu, GMU_PWR_COL_KEEPALIVE, 1);
	*(volatile uint32_t *)(cp_memory + SCRATCH_OFF + SCRATCH_FENCE) = 0;
	darwin_barrier();
	(void)PE_parse_boot_argn("a618_level", &a618_level, sizeof(a618_level));
	a618_level = MAX(1u, MIN(a618_level, gx_levels - 1));
	if (!gpu_speed(a618_level)) {
		a618_level = GX_BOOT_LEVEL;
	}
	a618_kept = a618_ours = true;
	if (!client_test()) {
		a618_kept = false;
		gpu_wr(gmu, GMU_PWR_COL_KEEPALIVE, 0);
		return false;
	}
	return true;
}

/* The run is ending: what the core has been given it finishes, then everything is given back as a stage 7 does. */
void
a618_gpu_stop(void)
{
	bool done = false;

	if (!a618_kept) {
		return;
	}
	for (unsigned i = 0; i < 5000 && !(done = a618_gpu_done(a618_fence)); i++) {
		delay(100);
	}
	printf("a618: the GPU is given back (%s; %u submissions)\n", done ? "it had finished" : "STILL AT WORK", a618_fence);
	a618_kept = false;
	gpu_w(A6XX_CP_SQE_CNTL, 0);
	if (!zap_shutdown() && zap_running()) {
		return;
	}
	gpu_wr(gmu, GMU_PWR_COL_KEEPALIVE, 0);
	gmu_oob_clear(OOB_GPU);
	gpu_gx_slumber();
	gpu_gmu_reset();
	smmu_release();
}

/* A panic, or the way back to the loader: only that nothing of the GPU writes to memory any more. */
void
a618_gpu_quiesce(void)
{
	if (!a618_kept) {
		return;
	}
	a618_kept = false;
	gpu_w(A6XX_CP_SQE_CNTL, 0);
	gpu_wr(gmu, GMU_CM3_SYSRESET, 1);
	for (unsigned i = 0; i < 3; i++) {
		gpu_wr(smmu_base, SMMU_SMR(i), 0);
		gpu_wr(smmu_base, SMMU_S2CR(i), 0x200ff);       /* (as the firmware leaves them: to fault) */
	}
}

static void
a618_run(int mode)
{
	uint32_t gx_gdscr;

	printf("a618: Adreno 618 bring-up, stage %d (GPU 0x%x, GMU 0x%x, gpucc 0x%x, SMMU 0x%x)\n",
	    mode, GPU_PA, GMU_PA, GPUCC_PA, SMMU_PA);
	gcc = ml_io_map(GCC_PA, GCC_SIZE);
	cc = ml_io_map(GPUCC_PA, GPUCC_SIZE);
	if (gcc == 0 || cc == 0) {
		printf("a618: GCC/GPU CC map failed\n");
		return;
	}
	bool cx_up = gpu_report(&gx_gdscr);
	if (mode >= 2 && !cx_up) {
		if (!gpu_power_cx()) {
			printf("a618: CX power-up failed; GMU not read\n");
			return;
		}
		cx_up = gpu_report(&gx_gdscr);
	}
	if (!cx_up) {
		printf("a618: CX domain unpowered or unclocked; GMU not read\n");
		return;
	}
	if (!gpu_map_gmu()) {
		return;
	}
	gpu_report_gmu(gx_gdscr);
	if (mode >= 2) {
		gpu_smmu_probe();
		gpu_tcm_test();
	}
	if (mode < 3) {
		printf("a618: stage %d complete\n", mode);
		return;
	}

	size_t fwsize = 0;
	const uint8_t *fw = fw_get("a618_gmu.bin", &fwsize);
	if (fw == NULL) {
		printf("a618: no fw/a618_gmu.bin in the small image; GMU not booted\n");
		return;
	}
	if (mode == 3) {
		bool ok = gpu_gmu_boot((const uint32_t *)(uintptr_t)fw, fwsize, true);
		printf("a618: stage 3 %s\n", ok ? "complete: GMU firmware boots" : "FAILED");
		return;
	}

	/* KGSL order: GMU memory and IOMMU at probe, HFI table, then the boot. */
	if (!gpu_gmem_alloc() || !gpu_smmu_gmu()) {
		printf("a618: GMU memory/SMMU setup failed; GMU not booted\n");
		return;
	}
	if (!gpu_dcvs_votes()) {
		printf("a618: no DCVS votes; GMU not booted\n");
		return;
	}
	if (mode >= 7 && !gpu_cp_memory()) {
		printf("a618: CP memory setup failed; GMU not booted\n");
		return;
	}
	gpu_hfi_table();
	bool booted = gpu_gmu_boot((const uint32_t *)(uintptr_t)fw, fwsize, false);
	bool rail = false, gx = false;
	if (booted && mode >= 5) {
		rail = gpu_gx_rail_on();
		gx = rail && gpu_sptprac(true);
	}
	if (booted && (mode < 5 || gx) && gpu_hfi_start() && mode >= 5) {
		if (!gpu_gx_test(mode) || a618_kept) {
			return;
		}
	} else if (rail) {
		/* GX was voted on but the start did not complete: power it down again. */
		gmu_oob_clear(OOB_BOOT_SLUMBER);
		gpu_gx_slumber();
	}
	gpu_gmu_reset();
	smmu_release();
	printf("a618: stage %d finished\n", mode);
}

/* ------------------------------------------------------------------ */
/* The signed zap shader, through TrustZone                             */
/* ------------------------------------------------------------------ */

/*
 * INIT_IMAGE takes the .mdt (ELF header, program headers, hashes), MEM_SETUP the place, then every loadable segment
 * that is not the hashes (fw/a615_zap.bNN) is put there, and AUTH_AND_RESET has TrustZone verify and start it.
 */
#define PAS_GPU                 13
#define ZAP_REGION_PA           0x93b15000ull   /* dt: gpu_region@93b15000 */
#define ZAP_REGION_SIZE         0x2000u
#define MDT_MAX_PHDRS          16u
#define PT_LOAD                 1u
#define QCOM_MDT_TYPE_MASK      (7u << 24)
#define QCOM_MDT_TYPE_HASH      (2u << 24)
#define QCOM_MDT_RELOCATABLE    (1u << 27)

enum zap_result { ZAP_OK, ZAP_ERROR, ZAP_UNFINISHED };
static bool zap_unfinished, zap_authenticated, zap_attempted;

static enum zap_result
zap_call(const char *name, uint32_t cmd, uint32_t arginfo, uint64_t arg1, uint64_t arg2)
{
	uint64_t answer = ~0ull;
	int status;

	next("TrustZone PAS %s (%#llx, %#llx)", name, arg1, arg2);
	darwin_barrier();
	status = darwin_scm_call(SCM_64 | SCM_SIP | SCM_CALL(2, cmd), arginfo, PAS_GPU, arg1, arg2, &answer);
	darwin_barrier();
	printf("a618: TrustZone PAS %s: status %d, answer %d\n", name, status, (int32_t)answer);
	if (status == SCM_GAVE_UP) {
		zap_unfinished = true;
		return ZAP_UNFINISHED;
	}
	return status == 0 && (int32_t)answer == 0 ? ZAP_OK : ZAP_ERROR;
}

static uint32_t
u32le(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t
u16le(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static bool
zap_running(void)
{
	return zap_unfinished || zap_authenticated;
}

/*
 * Load, authenticate and start the zap shader; true when AUTH_AND_RESET
 * completed with status 0. After a failure the caller must still call
 * zap_shutdown() if zap_running().
 */
static bool
zap_load(void)
{
	const uint8_t *mdt, *seg;
	size_t mdt_size = 0, seg_size = 0;
	bool ok = false;

	if (zap_attempted) {
		printf("a618: zap already attempted this boot\n");
		return false;
	}
	zap_attempted = true;
	if ((mdt = fw_get("a615_zap.mdt", &mdt_size)) == NULL || mdt_size < 52 + 32 || mdt_size > 0x4000) {
		printf("a618: a615_zap.mdt missing or invalid\n");
		return false;
	}
	const uint8_t *e = mdt;
	uint32_t phoff = u32le(e + 28);
	unsigned phnum = u16le(e + 44);
	if (u32le(e) != 0x464c457f || e[4] != 1 || e[5] != 1 || u16le(e + 42) != 32 || phnum == 0 ||
	    phnum > MDT_MAX_PHDRS || phoff < 52 || phoff + 32u * phnum > mdt_size) {
		printf("a618: a615_zap.mdt is not a Qualcomm ELF32 (magic %#x phnum %u phoff %u)\n", u32le(e), phnum, phoff);
		goto out;
	}
	/* qcom_mdt_load: extent of the loadable, non-hash segments, relocatable or fixed. */
	uint64_t min_addr = ~0ull, max_addr = 0;
	bool relocate = false;
	for (unsigned i = 0; i < phnum; i++) {
		const uint8_t *p = e + phoff + 32 * i;
		uint32_t type = u32le(p), paddr = u32le(p + 12), memsz = u32le(p + 20), flags = u32le(p + 24);
		printf("a618: zap phdr %u: type %u off %#x paddr %#x filesz %#x memsz %#x flags %#x\n",
		    i, type, u32le(p + 4), paddr, u32le(p + 16), memsz, flags);
		if (type != PT_LOAD || (flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH || memsz == 0) {
			continue;
		}
		relocate |= !!(flags & QCOM_MDT_RELOCATABLE);
		min_addr = MIN(min_addr, paddr);
		max_addr = MAX(max_addr, (uint64_t)(paddr + memsz + 0xfff) & ~0xfffull);
	}
	if (min_addr == ~0ull || max_addr <= min_addr || max_addr - min_addr > ZAP_REGION_SIZE) {
		printf("a618: zap extent %#llx-%#llx does not fit the 0x%x byte carve-out\n", min_addr, max_addr, ZAP_REGION_SIZE);
		goto out;
	}
	uint32_t mem_size = (uint32_t)(max_addr - min_addr);
	printf("a618: zap: %s image, %u bytes at %#llx (carve-out %#llx)\n", relocate ? "relocatable" : "fixed", mem_size,
	    relocate ? ZAP_REGION_PA : min_addr, ZAP_REGION_PA);
	if (!relocate && min_addr != ZAP_REGION_PA) {
		printf("a618: fixed-address zap outside the carve-out; not loaded\n");
		goto out;
	}

	/* Metadata: the .mdt bytes in physically contiguous, non-cacheable memory (dma_alloc_coherent in Linux). */
	vm_offset_t kva;
	uint64_t meta_pa;
	if (!dma_alloc(mdt_size, &kva, &meta_pa)) {
		goto out;
	}
	memcpy((void *)kva, mdt, mdt_size);
	darwin_barrier();
	printf("a618: zap metadata %lu bytes at PA %#llx\n", (unsigned long)mdt_size, meta_pa);

	/* SCM_ARGS(2, VAL, RW) = 2 | (2 << 6) = 0x82 */
	enum zap_result res = zap_call("INIT_IMAGE", 1, 0x82, meta_pa, 0);
	if (res != ZAP_OK) {
		goto out;
	}
	if (pmap_valid_page((ppnum_t)(ZAP_REGION_PA >> PAGE_SHIFT))) {
		printf("a618: the place of the zap shader is memory this kernel uses; not loaded\n");
		goto out_shutdown;
	}
	res = zap_call("MEM_SETUP", 2, 3, ZAP_REGION_PA, mem_size);
	if (res != ZAP_OK) {
		goto out_shutdown;
	}
	/* (as device memory: nothing is read ahead of what is asked for, and what is beside it is not ours) */
	vm_offset_t region = ml_io_map((vm_offset_t)ZAP_REGION_PA, ZAP_REGION_SIZE);
	if (!region) {
		printf("a618: zap carve-out map failed\n");
		goto out_shutdown;
	}
	/* Zero the extent, then copy each segment from a615_zap.bNN (size must equal p_filesz). */
	for (uint32_t o = 0; o < mem_size; o += 4) {
		*(volatile uint32_t *)(region + o) = 0;
	}
	for (unsigned i = 0; i < phnum; i++) {
		const uint8_t *p = e + phoff + 32 * i;
		uint32_t type = u32le(p), paddr = u32le(p + 12), filesz = u32le(p + 16), memsz = u32le(p + 20), flags = u32le(p + 24);
		if (type != PT_LOAD || (flags & QCOM_MDT_TYPE_MASK) == QCOM_MDT_TYPE_HASH || memsz == 0 || filesz == 0) {
			continue;
		}
		char name[24];
		snprintf(name, sizeof(name), "a615_zap.b%02u", i);
		if ((seg = fw_get(name, &seg_size)) == NULL || seg_size != filesz || filesz > memsz) {
			printf("a618: %s missing or %lu bytes (want %u)\n", name, (unsigned long)seg_size, filesz);
			goto out_shutdown;
		}
		uint64_t off = (relocate ? (uint64_t)paddr - min_addr : (uint64_t)paddr - ZAP_REGION_PA);
		if (off + filesz > mem_size) {
			printf("a618: zap segment %u outside the image\n", i);
			goto out_shutdown;
		}
		const uint8_t *s = seg;
		for (uint32_t o = 0; o < filesz; o += 4) {
			uint32_t w = 0;
			for (uint32_t b = 0; b < 4 && o + b < filesz; b++) {
				w |= (uint32_t)s[o + b] << (8 * b);
			}
			*(volatile uint32_t *)(region + off + o) = w;
		}
		printf("a618: zap segment %u (%s): %u bytes -> carve-out +%#llx\n", i, name, filesz, off);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	res = zap_call("AUTH_AND_RESET", 5, 1, 0, 0);
	if (res == ZAP_OK) {
		zap_authenticated = true;
		printf("a618: signed zap authenticated and started\n");
		ok = true;
	}
	goto out;

out_shutdown:
	if (!zap_unfinished) {
		(void)zap_call("SHUTDOWN", 6, 1, 0, 0);
	}
out:
	return ok;
}

/* SHUTDOWN after a successful or partial load; true when quiesced (or never started). */
static bool
zap_shutdown(void)
{
	if (zap_unfinished) {
		return false;
	}
	if (!zap_authenticated) {
		return true;
	}
	bool stopped = zap_call("SHUTDOWN", 6, 1, 0, 0) == ZAP_OK;
	printf("a618: zap shutdown %s\n", stopped ? "complete" : "FAILED");
	if (stopped) {
		zap_authenticated = false;
	}
	return stopped;
}

static void
a618_thread(void *arg, wait_result_t wr)
{
#pragma unused(arg, wr)
	notes_open();
	if (a618_mode < 100) {          /* (a618=100: only what the run before this one said) */
		wdt_on();
		a618_run(a618_mode);
	}
	wdt_off_and_notes_closed();
	if (a618_kept) {
		darwin_gpu_addresses(CLIENT_START, CLIENT_SIZE);
		printf("a618: THE GPU STAYS ON for the system to draw with, at %u MHz: the service DarwinGPU\n", a618_gpu_mhz());
		DarwinGPUStart();
	}
	(void)thread_terminate(current_thread());
}

void
miatoll_a618_init(void)
{
	thread_t thread;

	if (!darwin_is_miatoll() || !PE_parse_boot_argn("a618", &a618_mode, sizeof(a618_mode)) || a618_mode <= 0) {
		return;
	}
	(void)PE_parse_boot_argn("a618_slow", &a618_slow, sizeof(a618_slow));
	if (a618_mode > 8 && a618_mode < 100) {
		a618_mode = 8;
	}
	if (kernel_thread_start(a618_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
