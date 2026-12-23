/*
 * Bluetooth: Qualcomm's controllers on a UART of the SoC as two phones have them wired -- redwood's WCN6750 and
 * miatoll's WCN3990 (below) -- powered, identified, given the phone's own firmware, and handed to Darwin's bluetoothd
 * (board/bt_host.c carries the packets). What the two differ in is struct chip.
 *
 * The WCN6750's wiring, from the phone's Android device tree (bt_wcn6750, qupv3_se7_4uart):
 *   the UART        serial engine 7 of the first QUP (0x99c000), pins 28 CTS, 29 RFR, 30 TX, 31 RX (function 1,
 *                   "qup07"), its interrupt SPI 608
 *   the controller  BT_EN on pin 85 (qcom,bt-reset-gpio), its SW_CTRL on 86; the WLAN's enable (84) is the Wi-Fi
 *                   driver's (board/wifi.c) and not touched
 *   its supplies    by RPMh: vdd-io PM7325 L19 1.8 V; vdd-aon, -dig, -rfacmn, -rfa-0p8 PM7325 S7 0.824 V; vdd-rfa1
 *                   S1 1.872 V; vdd-rfa2 S8 1.256 V; vdd-ipa-2p2 PM8350C S1 2.2 V; vdd-asd PM8350C L11 2.8 V (qcom,bt-vdd-*-
 *                   config's lowest; S7, S1 and S8 are the Wi-Fi radio's too, at the same voltages in its node, and
 *                   L19 and L11 the FM radio's, ditto -- so they are switched on here and never off again)
 *   its firmware    the phone's /vendor/bt_firmware/image: msbtfw11.mbn (the patch) and msnv11.bin (its
 *                   configuration), in the small image's fw/ (firmware/redwood/fw/)
 * The clocks (Linux's gcc-sc7280.c): the serial engine's and its wrapper's AHB and core clocks by vote in the global
 * clock controller, the engine's own rate from its RCG -- or, where the firmware has left that RCG in dynamic frequency
 * mode, by choosing one of its preset rates in the engine (as board/goodix.c does for the touch screen's).
 *
 * What is sent, in Linux's order (drivers/bluetooth/hci_qca.c, btqca.c, for the WCN6750): the supplies, BT_EN low then
 * high, 50 ms each; the version (EDL_PATCH_GETVER) at 115200 baud; the patch configuration; the patch, an ELF file
 * answered only at its end; the NVM, made fit for this host (board/bt_wcn6750_qca.h: the UART's speed the one the host runs at,
 * no in-band or deep sleep, Darwin's address for it, one bit the Wi-Fi of the chip minds); the controller's logging
 * off; HCI_Reset. The UART runs at 3.2 Mbit/s from the version on, as in Linux (bt_baud=115200: at the ROM's speed).
 *
 * The WCN3990 on miatoll (Redmi Note 9S family, SM7125), from its Android device tree (bt_wcn3990, qcom,qup_uart@88c000)
 * and Linux's gcc-sc7180.c and pinctrl-sc7180.c:
 *   the UART        serial engine 3 of the first QUP (0x88c000), pins 38 CTS, 39 RFR, 40 TX, 41 RX (function 1,
 *                   "qup03") in the TLMM's south tile, its interrupt SPI 604
 *   the controller  no enable pin and no SW_CTRL: with its supplies on, a circuit of its own listens on the UART's line,
 *                   and a single byte there switches it: 0xc0 at 2400 baud off, 0xfc at 115200 on (hci_qca.c,
 *                   qca_regulator_init, qca_send_power_pulse)
 *   its supplies    by RPMh: vdd-io PM6150 L10 1.8 V, vdd-xtal PM6150L L1 1.8 V, vdd-core L2 1.304 V, vdd-pa L10 3 V, and
 *                   RF clock 2 (sc7180.dtsi: the WCN3990's Bluetooth node's clock). All but the first are the Wi-Fi radio's
 *                   on the same chip as well, at the same voltages (board/wifi.c): switched off and on to start the chip from
 *                   nothing while the Wi-Fi has not voted for them, never off again after that
 *   its firmware    the phone's /vendor/bt_firmware/image: crbtfwNN.tlv and crnvNN.bin, NN by its ROM's version (32 on the
 *                   Redmi Note 9 Pro this was tried on), in the small image's fw/
 * It answers Qualcomm's commands another way (board/bt_wcn6750_qca.h) and says at the new speed that it has changed to it;
 * no patch configuration is sent, nor its logging turned off: what it logs is passed over here.
 *
 * Levels, boot-arg bt=N: -1 reads and says (the engine, its clocks and their preset rates, the pins, the supplies in
 * the command database), nothing written; 1 powers the controller, reads its version, and powers it down at the run's
 * end; 2 does all of it and hands the controller to Darwin. bt_fw=0 hands it over as its ROM runs, without the
 * firmware.
 *
 * Registers: Linux's drivers/tty/serial/qcom_geni_serial.c, drivers/soc/qcom/qcom-geni-se.c and
 * drivers/pinctrl/qcom/pinctrl-msm.c. After board/bt_uart.c, which is written for a controller whose enable is a PMIC's
 * GPIO and takes its wiring from the board; this one has the WCN6750's as redwood has it (the board's feature
 * "bluetooth-wcn6750") and is what ran there, and miatoll's, as that phone's other drivers do (board/miatoll.h).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/board/bt.h>
#include <sys/board/input.h>            /* darwin_spmi_lock() */

#define DARWIN_MMIO_SYNC        /* (each write reaches the device before the next line runs, as before) */
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#include "qcom_cc.h"
#include "bt_hci.h"
#include "bt_wcn6750_qca.h"
#include "miatoll.h"

DARWIN_DEFINE_SAY(ml_get_interrupts_enabled())

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void darwin_rpmh_lock(void);
extern void darwin_rpmh_unlock(void);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
#include "spmi.h"
extern kern_return_t thread_terminate(thread_t thread);
extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);   /* board/image.c */

/* ---- where things are ---------------------------------------------------------------------------------------- */

/* Where the blocks are comes from the board's table: the serial engine and its wrapper from the board's
 * bt-wcn6750 { } (qupv3_se7_4uart at 0x99c000 and qupv3_0's wrapper at 0x9c0000 on redwood), the clock controller,
 * the pins and RPMh from the SoC's file; miatoll's serial engine and tile of pins are in its struct chip. What is fixed
 * here is how big each block is. */
#define SE_SIZE                 0x4000UL
#define QUP_SIZE                0x2000UL
#define GCC_SIZE                0x1f0000UL
#define TLMM_SIZE               0x100000UL
#define CMD_DB_SIZE             0x20000UL
#define RSC_SIZE                0x10000UL
#define PIN_FUNCTION_UART       1               /* "qup07" on gpio28..31 (pinctrl-sc7280.c), "qup03" on gpio38..41 (-sc7180.c) */
#define PIN_NONE                (-1)

/* the global clock controller (gcc-sc7280.c; gcc-sc7180.c has these where it has them) */
#define GCC_VOTE                0x52008         /* the application processor's branch votes */
#define VOTE_QUP0_M_AHB         (1u << 6)
#define VOTE_QUP0_S_AHB         (1u << 7)
#define VOTE_QUP0_CORE          (1u << 8)
#define VOTE_QUP0_CORE_2X       (1u << 9)
#define VOTES                   (VOTE_QUP0_M_AHB | VOTE_QUP0_S_AHB | VOTE_QUP0_CORE | VOTE_QUP0_CORE_2X | chip->vote)
#define CBCR_M_AHB              0x17004         /* bit 31: the clock is off */
#define CBCR_S_AHB              0x17008
/* the engine's RCG: its command register (chip->rcg); then cfg, m, n, d */
#define RCG_CMD                 0x00            /* bit 0: take the new configuration */
#define RCG_CFG                 0x04            /* [4:0] 2*divider-1, [10:8] source, [13:12] mode */
#define RCG_M                   0x08
#define RCG_N                   0x0c
#define RCG_D                   0x10
#define RCG_DFSR                0x14            /* bit 0: the engine chooses among preset rates itself */
#define RCG_PERF_CFG(l)         (0x1c + 4 * (l))
#define RCG_PERF_M(l)           (0x5c + 4 * (l))
#define RCG_PERF_N(l)           (0x9c + 4 * (l))
#define CLOCK_OFF               (1u << 31)
#define XO_HZ                   19200000u

/* the serial engine (qcom_geni_serial.c, qcom-geni-se.c) */
#define GENI_FORCE_DEFAULT      0x020
#define GENI_OUTPUT_CTRL        0x024
#define GENI_CGC_CTRL           0x028
#define SE_GENI_STATUS          0x040
#define GENI_SER_M_CLK_CFG      0x048
#define GENI_SER_S_CLK_CFG      0x04c
#define GENI_IF_DISABLE_RO      0x064
#define GENI_FW_REVISION_RO     0x068
#define SE_GENI_CLK_SEL         0x07c
#define SE_UART_LOOPBACK_CFG    0x22c
#define SE_GENI_BYTE_GRAN       0x254
#define SE_GENI_DMA_MODE_EN     0x258
#define SE_UART_TX_TRANS_CFG    0x25c           /* bit 1: CTS ignored */
#define SE_GENI_TX_PACKING_CFG0 0x260
#define SE_GENI_TX_PACKING_CFG1 0x264
#define SE_UART_TX_WORD_LEN     0x268
#define SE_UART_TX_STOP_BIT_LEN 0x26c
#define SE_UART_TX_TRANS_LEN    0x270
#define SE_UART_RX_TRANS_CFG    0x280
#define SE_GENI_RX_PACKING_CFG0 0x284
#define SE_GENI_RX_PACKING_CFG1 0x288
#define SE_UART_RX_WORD_LEN     0x28c
#define SE_UART_RX_STALE_CNT    0x294
#define SE_UART_TX_PARITY_CFG   0x2a4
#define SE_UART_RX_PARITY_CFG   0x2a8
#define SE_UART_MANUAL_RFR      0x2ac
#define SE_GENI_M_CMD0          0x600
#define SE_GENI_M_CMD_CTRL      0x604           /* bit 2 cancel, bit 1 abort */
#define SE_GENI_M_IRQ_STATUS    0x610
#define SE_GENI_M_IRQ_EN        0x614
#define SE_GENI_M_IRQ_CLEAR     0x618
#define SE_GENI_S_CMD0          0x630
#define SE_GENI_S_CMD_CTRL      0x634
#define SE_GENI_S_IRQ_STATUS    0x640
#define SE_GENI_S_IRQ_EN        0x644
#define SE_GENI_S_IRQ_CLEAR     0x648
#define SE_GENI_TX_FIFO         0x700
#define SE_GENI_RX_FIFO         0x780
#define SE_GENI_TX_FIFO_STATUS  0x800           /* [27:0] words in it */
#define SE_GENI_RX_FIFO_STATUS  0x804           /* [24:0] words; bit 31 the last word is partial, [30:28] its bytes */
#define SE_GENI_TX_WATERMARK    0x80c
#define SE_GENI_RX_WATERMARK    0x810
#define SE_GENI_RX_RFR_WATERMARK 0x814
#define SE_DMA_TX_IRQ_CLR       0xc44
#define SE_DMA_RX_IRQ_CLR       0xd44
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_HW_PARAM_0           0xe24           /* TX FIFO: [21:16] depth in words, [29:24] width in bits */
#define SE_HW_PARAM_1           0xe28           /* RX FIFO, the same */
#define SE_DMA_GENERAL_CFG      0xe30
#define QUP_HW_VER              0x004           /* of the wrapper */

#define UART_START              (1u << 27)      /* UART_START_TX in M_CMD0, UART_START_READ in S_CMD0 */
#define SE_MANUAL_RFR_EN        (1u << 31)      /* in SE_UART_MANUAL_RFR: the RFR line as the next bit says */
#define SE_RFR_NOT_READY        (1u << 1)
#define M_CMD_DONE              (1u << 0)
#define M_CMD_CANCEL            (1u << 4)
#define M_CMD_ABORT             (1u << 5)
#define M_ERRORS                0x3300002eu     /* command failure, overrun, illegal command, abort */
#define S_ERRORS                0x3300002eu
#define UART_RX_WM              2               /* words in the RX FIFO that interrupt (qcom_geni_serial.c) */
#define BAUD_START              115200u         /* the controller's ROM's, and the host's until bt_baud= says more */

/* RPMh (cmd-db.c, rpmh-rsc.c): the regulators by name, written through the first "active" command slot set */
#define TCS(r)                  (rsc + 0xd00 + (r))
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_WAIT_FOR_COMPLETION 0x10
#define TCS_CONTROL             0x14
#define TCS_CONTROL_ENABLE      (1u << 16)
#define TCS_CONTROL_TRIGGER     (1u << 24)
#define TCS_STATUS              0x18            /* 0 while busy */
#define TCS_CMD_ENABLE          0x1c
#define TCS_CMD_MSGID(n)        (0x30 + 20 * (n))
#define TCS_CMD_ADDR(n)         (0x34 + 20 * (n))
#define TCS_CMD_DATA(n)         (0x38 + 20 * (n))
#define MSGID_WRITE_4_BYTES     0x10008
#define MSGID_RESPONSE          0x100
#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

static const struct supply {
	const char *name;               /* in the command database */
	uint32_t millivolts;
	bool ldo;
	const char *what;
	bool alone;                     /* nothing but this chip's radio is on it: it can be switched off to start the chip anew */
} wcn6750_supplies[] = {
	{ "ldob19", 1800, true, "vdd-io (PM7325 L19)" },
	{ "smpb7", 824, false, "vdd-aon, -dig, -rfacmn, -rfa-0p8 (PM7325 S7)" },
	{ "smpb1", 1872, false, "vdd-rfa1 (PM7325 S1)" },
	{ "smpb8", 1256, false, "vdd-rfa2 (PM7325 S8)" },
	{ "smpc1", 2200, false, "vdd-ipa-2p2 (PM8350C S1)" },
	{ "ldoc11", 2800, true, "vdd-asd (PM8350C L11)" },
}, wcn3990_supplies[] = {
	{ "ldoa10", 1800, true, "vdd-io (PM6150 L10)" },
	{ "ldoc1", 1800, true, "vdd-xtal (PM6150L L1)", true },
	{ "ldoc2", 1304, true, "vdd-core (PM6150L L2)", true },
	{ "ldoc10", 3000, true, "vdd-pa (PM6150L L10)", true },
};
#define SUPPLIES_MOST           6

/* A controller, its wiring on its phone and what of its bring-up is its own */
static const struct chip {
	const char *name;               /* the log's word for it, and Darwin's */
	/* its files in fw/: a name, the two digits of its ROM's version, and the patch's kind (or its other kind) */
	const char *patch, *kind, *other_kind, *nvm;
	const char *files_to;           /* ... and where the phone's own go in this tree */
	uint32_t serial_engine, wrapper;        /* 0: the board's bt-wcn6750 { } has them */
	uint32_t tile;                  /* the window its pins are in; 0: the SoC file's, one for all pins */
	uint32_t intid;                 /* the UART's interrupt (level-triggered) */
	uint8_t engine;                 /* the serial engine's number, for the log */
	uint8_t cts, rfr, tx, rx;
	int16_t bt_en, sw_ctrl;
	uint32_t vote;                  /* the engine's clock in GCC_VOTE */
	uint32_t core, core_2x, clock, rcg;     /* in the GCC: the CBCRs of the wrapper's core clocks and the engine's, its RCG */
	const struct supply *supplies;
	unsigned supply_count;
	const char *reference;          /* an RF clock of RPMh's it needs voted for, NULL: none */
	bool wcn3990;                   /* the older kind: switched by bytes on the line, answers by vendor events */
} wcn6750 = {
	.name = "the WCN6750's Bluetooth",
	.patch = "msbtfw", .kind = "mbn", .other_kind = "tlv", .nvm = "msnv", .files_to = "firmware/redwood/fw/",
	.intid = 32 + 608,              /* dt: interrupts-extended <&intc GIC_SPI 608 IRQ_TYPE_LEVEL_HIGH> */
	.engine = 7, .cts = 28, .rfr = 29, .tx = 30, .rx = 31, .bt_en = 85, .sw_ctrl = 86,
	.vote = 1u << 17, .core = 0x23000, .core_2x = 0x23008, .clock = 0x1785c, .rcg = 0x17860,
	.supplies = wcn6750_supplies, .supply_count = sizeof(wcn6750_supplies) / sizeof(wcn6750_supplies[0]),
}, wcn3990 = {
	.name = "the WCN3990's Bluetooth",
	.patch = "crbtfw", .kind = "tlv", .nvm = "crnv", .files_to = "firmware/miatoll/fw/",
	.serial_engine = 0x0088c000, .wrapper = 0x008c0000, .tile = 0x03d00000,
	.intid = 32 + 604,              /* dt: interrupts-extended <&intc GIC_SPI 604 IRQ_TYPE_LEVEL_HIGH> */
	.engine = 3, .cts = 38, .rfr = 39, .tx = 40, .rx = 41, .bt_en = PIN_NONE, .sw_ctrl = PIN_NONE,
	.vote = 1u << 13, .core = 0x1700c, .core_2x = 0x17014, .clock = 0x173c0, .rcg = 0x173c4,
	.supplies = wcn3990_supplies, .supply_count = sizeof(wcn3990_supplies) / sizeof(wcn3990_supplies[0]),
	.reference = "rfclka2", .wcn3990 = true,
};
static const struct chip *chip = &wcn6750;

static vm_offset_t se, qup, gcc, tlmm, cmd_db, rsc;
static int level;                       /* bt= */

/*
 * sysctl kern.darwin.bt_state, what this driver has done with the controller: 0 nothing (bt=0, or another board), 1 its
 * bring-up under way, 2 it is Darwin's (bluetoothd may open it), 3 identified only (bt=1), -1 its bring-up failed and
 * it is powered down. Read by BlueTool's stand-in (darwin/userland/inject_bluetool.c), which answers bluetoothd's
 * "boot" and "init" by it: the controller is booted here, not by BlueTool.
 */
static int bt_state;
SYSCTL_DECL(_kern_darwin);
SYSCTL_INT(_kern_darwin, OID_AUTO, bt_state, CTLFLAG_RD | CTLFLAG_LOCKED, &bt_state, 0,
    "the Bluetooth controller: 0 none, 1 coming up, 2 Darwin's, 3 identified only, -1 failed");
static bool leaving;                    /* on the way back to the loader: no sleeping, no locks */
static bool en_changed, pins_changed, uart_changed, rcg_changed;
static uint32_t saved_pins[6], saved_rcg[5], saved_clk_sel;
static struct darwin_cc gcc_cc = { .name = "gcc" };
static struct darwin_cc_journal gcc_votes;      /* the votes clocks_on() added: dropped at cleanup */
static uint32_t source_hz, clock_select, sampling;
static uint32_t baud = BAUD_START;      /* the UART's speed now */
static bool dfs;

#define SE(r)                   (se + (r))
#define GCC(r)                  (gcc + (r))
#define RCG(r)                  (gcc + chip->rcg + (r))

/* time.h's sleep_ms(), but on the way back to the loader a wait that does not sleep (as fts_sleep_ms()) */
static char sleep_event;
static void
bt_sleep_ms(uint32_t ms)
{
	if (leaving) {
		delay_for_interval(ms, NSEC_PER_MSEC);
		return;
	}
	assert_wait_timeout((event_t)&sleep_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- pins (TLMM, pinctrl-msm.c) ------------------------------------------------------------------------------- */

#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define PULL_NONE               0
#define PULL_DOWN               1
#define PULL_UP                 3

static void
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	wr(GPIO_CFG(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0));
}

static void
gpio_set(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static bool
gpio_get(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

/* The controller's pins, the UART's four first; how many of them it has */
static unsigned
pins_of(unsigned pins[6])
{
	pins[0] = chip->cts, pins[1] = chip->rfr, pins[2] = chip->tx, pins[3] = chip->rx;
	if (chip->bt_en == PIN_NONE) {
		return 4;
	}
	pins[4] = (unsigned)chip->bt_en, pins[5] = (unsigned)chip->sw_ctrl;
	return 6;
}

/* What its SW_CTRL says: 0 where there is none */
static unsigned
sw_ctrl(void)
{
	return chip->sw_ctrl == PIN_NONE ? 0 : gpio_get((unsigned)chip->sw_ctrl);
}

/* ---- the supplies (RPMh) ------------------------------------------------------------------------------------ */

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

/* A resource's RPMh address by its name in the command database the boot loader left; 0: none */
static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512 ||
		    slave->header_offset + (uint32_t)slave->count * sizeof(*entry) > CMD_DB_SIZE - sizeof(*db)) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

static bool
rpmh_wait(uint32_t reg, uint32_t mask, uint32_t value)
{
	for (int i = 0; i < 2000; i++) {
		if ((rd(TCS(reg)) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	say("bt: RPMh: register %#x stays %#x\n", reg, rd(TCS(reg)));
	return false;
}

/* Up to three writes to RPMh, done when this returns true (as board/fts.c, under the slot set's lock) */
static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_enable;
	bool done;

	darwin_rpmh_lock();
	irq_enable = rd(TCS(TCS_IRQ_ENABLE));
	for (int i = 0; rd(TCS(TCS_STATUS)) == 0; i++) {
		if (i > 2000) {
			darwin_rpmh_unlock();
			say("bt: RPMh: the command slots stay busy\n");
			return false;
		}
		sleep_us(100);
	}
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	for (unsigned i = 0; i < count; i++) {
		wr(TCS(TCS_CMD_MSGID(i)), MSGID_WRITE_4_BYTES | MSGID_RESPONSE);
		wr(TCS(TCS_CMD_ADDR(i)), address[i]);
		wr(TCS(TCS_CMD_DATA(i)), data[i]);
	}
	wr(TCS(TCS_WAIT_FOR_COMPLETION), (1u << count) - 1);
	wr(TCS(TCS_CMD_ENABLE), (1u << count) - 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable | 1);        /* (the status bit follows the enable; the interrupt stays masked) */
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER);
	done = rpmh_wait(TCS_IRQ_STATUS, 1, 1);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CMD_ENABLE), 0);
	wr(TCS(TCS_WAIT_FOR_COMPLETION), 0);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable);
	darwin_rpmh_unlock();
	return done;
}

/* Every supply found in the command database, and a regulator ("VRM", 4 in bits 19:16); and the clock, one of that kind too */
static bool
supplies_known(uint32_t addresses[SUPPLIES_MOST + 1])
{
	bool all = true;

	for (unsigned i = 0; i < chip->supply_count; i++) {
		const struct supply *supply = &chip->supplies[i];

		addresses[i] = rpmh_address(supply->name);
		say("bt: supply %s, %s: RPMh %#x\n", supply->name, supply->what, addresses[i]);
		if (addresses[i] == 0 || (addresses[i] >> 16 & 0xf) != 4) {
			say("bt: %s is no regulator RPMh knows\n", supply->name);
			all = false;
		}
	}
	addresses[SUPPLIES_MOST] = 0;
	if (chip->reference != NULL) {
		uint32_t address = rpmh_address(chip->reference);

		say("bt: reference clock %s: RPMh %#x\n", chip->reference, address);
		if (address == 0 || (address >> 16 & 0xf) != 4) {
			say("bt: %s is no clock RPMh knows\n", chip->reference);
			all = false;
		}
		addresses[SUPPLIES_MOST] = address;
	}
	return all;
}

static bool
supplies_on(const uint32_t addresses[SUPPLIES_MOST + 1])
{
	for (unsigned i = 0; i < chip->supply_count; i++) {
		const struct supply *supply = &chip->supplies[i];
		uint32_t address[3] = { addresses[i] + VRM_VOLTAGE, addresses[i] + VRM_ENABLE, addresses[i] + VRM_MODE };
		uint32_t data[3] = { supply->millivolts, 1, VRM_MODE_LDO_HPM };

		if (!rpmh_write(address, data, supply->ldo ? 3 : 2)) {
			say("bt: supply %s not switched on\n", supply->name);
			return false;
		}
	}
	if (chip->reference != NULL) {
		uint32_t address = addresses[SUPPLIES_MOST] + VRM_ENABLE, on = 1;       /* (clk-rpmh.c: 1 has it on) */

		if (!rpmh_write(&address, &on, 1)) {
			say("bt: reference clock %s not switched on\n", chip->reference);
			return false;
		}
	}
	say("bt: supplies on (%u)%s%s\n", chip->supply_count, chip->reference != NULL ? ", reference clock " : "",
	    chip->reference != NULL ? chip->reference : "");
	return true;
}

/*
 * A WCN3990 left without power for a moment, as Linux leaves it before each new attempt (hci_qca.c, qca_power_shutdown: the
 * byte, then the regulators). A reset by the phone's keys does not switch the radio's supplies off, and the chip can keep
 * something of the last system's: it took the byte that switches it on and answered no command, three times over, where a
 * start from Android had it answer the first (miatoll, 22 December 2026). Not once the Wi-Fi has voted for the same supplies:
 * that is this processor's vote too, and there is only one.
 */
extern bool darwin_wifi_supplies_voted(void);

static bool
supplies_off(const uint32_t addresses[SUPPLIES_MOST + 1])
{
	if (darwin_wifi_supplies_voted()) {
		say("bt: the Wi-Fi uses the chip's supplies: they stay on\n");
		return false;
	}
	for (unsigned i = chip->supply_count; i-- > 0;) {
		uint32_t address = addresses[i] + VRM_ENABLE, off = 0;

		if (chip->supplies[i].alone && !rpmh_write(&address, &off, 1)) {
			say("bt: supply %s not switched off\n", chip->supplies[i].name);
			return false;
		}
	}
	bt_sleep_ms(50);
	return true;
}

/*
 * What the PMICs' own registers say of what the chip runs on, for the log: the LDOs (0x08 bit 7: in regulation; 0x40 the
 * voltage asked for, 0x45 the mode, 0x46 bit 7 enabled) and the PM6150's clock buffers (0x46 bit 7). Read through the
 * arbiter's observer channels: nothing is changed.
 */
static void
pmic_look(const char *when)
{
	static const struct {
		uint16_t id;
		const char *name;
	} ldos[] = { { 0x149, "PM6150 L10" }, { 0x540, "PM6150L L1" }, { 0x541, "L2" }, { 0x549, "L10" }, { 0x54a, "L11" } };
	static struct darwin_spmi arb;
	static int known = -1;

	if (known < 0) {
		known = darwin_spmi_map(&arb);
	}
	if (!known) {
		return;
	}
	for (unsigned i = 0; i < sizeof(ldos) / sizeof(ldos[0]) + 16; i++) {
		bool ldo = i < sizeof(ldos) / sizeof(ldos[0]);
		uint16_t id = ldo ? ldos[i].id : (uint16_t)(0x050 + i - sizeof(ldos) / sizeof(ldos[0]));
		int channel = darwin_spmi_find(&arb, id, NULL);
		uint8_t type[2] = { 0 }, status[2] = { 0 }, c[8] = { 0 };
		const char *problem;

		if (channel < 0) {
			if (ldo) {
				say("bt: PMIC, %s: no channel for %#x (%s)\n", when, id, ldos[i].name);
			}
			continue;
		}
		darwin_spmi_lock();
		problem = darwin_spmi_read(darwin_spmi_observer(&arb, (uint32_t)channel), 0x04, type, 2);
		if (problem == NULL) {
			problem = darwin_spmi_read(darwin_spmi_observer(&arb, (uint32_t)channel), 0x08, status, 2);
		}
		if (problem == NULL) {
			problem = darwin_spmi_read(darwin_spmi_observer(&arb, (uint32_t)channel), 0x40, c, 8);
		}
		darwin_spmi_unlock();
		if (problem == NULL && type[0] == 0) {
			continue;
		}
		say("bt: PMIC, %s: %#05x %s type %02x/%02x status %02x %02x, 40..47 %02x %02x %02x %02x %02x %02x %02x %02x%s%s\n", when, id,
		    ldo ? ldos[i].name : "clock", type[0], type[1], status[0], status[1], c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
		    problem != NULL ? ": " : (c[6] & 0x80) ? ": on" : ": OFF", problem != NULL ? problem : "");
	}
}

/*
 * More than Linux switches on, for a WCN3990 that does not answer: every clock buffer in the command database (WITH clocks),
 * and the Wi-Fi radio's two other supplies. What each is, once, in the log
 */
static void
more_on(bool clocks)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;

	if (!clocks) {
		static const struct {
			const char *name;
			uint32_t millivolts;
		} more[] = { { "ldoc11", 3000 }, { "ldoa9", 640 } };    /* (as board/wifi.c votes for them) */

		for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++) {
			uint32_t base = rpmh_address(more[i].name);
			uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
			uint32_t data[3] = { more[i].millivolts, 1, VRM_MODE_LDO_HPM };

			if (base != 0 && (base >> 16 & 0xf) == 4) {
				say("bt: %s as well: %s\n", more[i].name, rpmh_write(address, data, 3) ? "on" : "not switched on");
			}
		}
		return;
	}
	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return;
	}
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512 ||
		    slave->header_offset + (uint32_t)slave->count * sizeof(*entry) > CMD_DB_SIZE - sizeof(*db)) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			char name[9] = { 0 };
			uint32_t address = entry[i].address + VRM_ENABLE, on = 1;

			memcpy(name, entry[i].id, 8);
			if (strnstr(name, "clk", sizeof(name)) == NULL || (entry[i].address >> 16 & 0xf) != 4) {
				continue;
			}
			say("bt: clock buffer %s (RPMh %#x): %s\n", name, entry[i].address, rpmh_write(&address, &on, 1) ? "on" : "not switched on");
		}
	}
}

/* ---- the clocks ---------------------------------------------------------------------------------------------- */

static uint32_t
rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { XO_HZ, 600000000, 0, 0, 0, 0, 300000000, 0 };      /* gcc_parent_map_0 */
	uint64_t hz = parent[cfg >> 8 & 7];
	uint32_t divider = cfg & 0x1f, mode = cfg >> 12 & 3;

	if (divider) {
		hz = hz * 2 / (divider + 1);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		if (n) {
			hz = hz * (m & 0xffff) / n;
		}
	}
	return (uint32_t)hz;
}

/*
 * A branch clock running: its CBCR's bit 31 clear -- or the branch in hardware-controlled gating (bit 1, HW_CTL), where
 * the hardware stops it while nothing uses it and that bit says nothing (clk-branch.c skips the check then: the wrapper's
 * S AHB clock is one, 0x8000000a while idle)
 */
static bool
branch_on(vm_offset_t cbcr, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		uint32_t v = rd(cbcr);

		if (!(v & CLOCK_OFF) || (v & 2)) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

static bool
wait_clear(vm_offset_t address, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		if (!(rd(address) & mask)) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

/* What the clocks are now; with ALL, the RCG's preset rates as well */
static void
clocks_say(bool all)
{
	say("bt: GCC votes %#x (ours %#x); M AHB %#x, S AHB %#x, core %#x, core 2x %#x, SE%u %#x; RCG cmd %#x cfg %#x m %#x n %#x, "
	    "DFSR %#x\n", rd(GCC(GCC_VOTE)), VOTES, rd(GCC(CBCR_M_AHB)), rd(GCC(CBCR_S_AHB)), rd(GCC(chip->core)), rd(GCC(chip->core_2x)),
	    chip->engine, rd(GCC(chip->clock)), rd(RCG(RCG_CMD)), rd(RCG(RCG_CFG)), rd(RCG(RCG_M)), rd(RCG(RCG_N)), rd(RCG(RCG_DFSR)));
	if (all && (rd(RCG(RCG_DFSR)) & 1)) {
		for (uint32_t l = 0; l < 8; l++) {
			say("bt: preset rate %u: %u Hz (cfg %#x m %#x n %#x)\n", l, rcg_rate(rd(RCG(RCG_PERF_CFG(l))), rd(RCG(RCG_PERF_M(l))),
			    rd(RCG(RCG_PERF_N(l)))), rd(RCG(RCG_PERF_CFG(l))), rd(RCG(RCG_PERF_M(l))), rd(RCG(RCG_PERF_N(l))));
		}
	}
}

/*
 * The engine's clock: a rate BAUD * SAMPLING divides exactly. In dynamic frequency mode the preset rate that does,
 * with the smallest divider; else the RCG set to 7.3728 MHz (GPLL0's even output, 300 MHz * 384/15625, as Linux's
 * table has it), divided by 4 at 115200 with 16 samples a bit.
 */
/*
 * The RCG (not in dynamic frequency mode) at GPLL0's even output, 300 MHz * M/N, for BAUD with SAMPLING samples a bit:
 * 7.3728 MHz (384/15625, divided by 4 at 115200 with 16) or 51.2 MHz (64/375, undivided at 3.2 Mbit/s) -- the
 * rates of Linux's table (gcc-sc7280.c, ftbl_gcc_qupv3_wrap0_s2_clk_src). false: no such rate here.
 */
static bool
rcg_set_for(uint32_t rate)
{
	uint32_t m, n;

	switch (rate * sampling) {
	case 115200u * 16:
	case 115200u * 32:
		m = 384, n = 15625;
		break;
	case 3200000u * 16:
		m = 64, n = 375;
		break;
	case 3200000u * 32:
		m = 128, n = 375;
		break;
	default:
		return false;
	}
	if (!wait_clear(RCG(RCG_CMD), 1, 500)) {
		say("bt: the engine's RCG is busy\n");
		return false;
	}
	wr(RCG(RCG_M), m);
	wr(RCG(RCG_N), ~(n - m) & 0xffff);
	wr(RCG(RCG_D), ~n & 0xffff);
	wr(RCG(RCG_CFG), 1 | 6 << 8 | 2 << 12);         /* undivided, GPLL0's even output, dual-edge M/N */
	wr(RCG(RCG_CMD), rd(RCG(RCG_CMD)) | 1);
	if (!wait_clear(RCG(RCG_CMD), 1, 500)) {
		say("bt: the engine's RCG does not take its configuration\n");
		return false;
	}
	source_hz = rcg_rate(rd(RCG(RCG_CFG)), rd(RCG(RCG_M)), rd(RCG(RCG_N)));
	clock_select = 0;
	return true;
}

/* In dynamic frequency mode: the preset rate that RATE * SAMPLING divides exactly, with the smallest divider */
static bool
preset_for(uint32_t rate)
{
	uint32_t want = rate * sampling, best = 0, level = 0;

	for (uint32_t l = 0; l < 8; l++) {
		uint32_t hz = rcg_rate(rd(RCG(RCG_PERF_CFG(l))), rd(RCG(RCG_PERF_M(l))), rd(RCG(RCG_PERF_N(l))));

		if (hz >= want && hz % want == 0 && (best == 0 || hz < best)) {
			best = hz;
			level = l;
		}
	}
	if (best == 0) {
		say("bt: no preset rate of the engine's clock is a multiple of %u Hz\n", want);
		return false;
	}
	source_hz = best;
	clock_select = level;
	return true;
}

static bool
clocks_on(void)
{
	uint32_t want = baud * sampling;

	gcc_cc.base = gcc;
	(void)darwin_cc_votes_on(&gcc_votes, &gcc_cc, GCC_VOTE, VOTES, "qup0");
	if (!branch_on(GCC(CBCR_M_AHB), 1000) || !branch_on(GCC(CBCR_S_AHB), 1000)) {
		say("bt: the wrapper's AHB clocks stay off\n");
		clocks_say(false);
		return false;
	}
	dfs = (rd(RCG(RCG_DFSR)) & 1) != 0;
	if (dfs) {
		if (!preset_for(baud)) {
			clocks_say(true);
			return false;
		}
	} else {
		for (unsigned i = 0; i < 5; i++) {
			saved_rcg[i] = rd(RCG(4 * i));
		}
		rcg_changed = true;
		if (!rcg_set_for(baud)) {
			return false;
		}
	}
	if (!branch_on(GCC(chip->clock), 1000)) {
		say("bt: the engine's clock stays off\n");
		clocks_say(false);
		return false;
	}
	say("bt: clocks on: the engine at %u Hz (%s %u), %u samples a bit, divider %u\n", source_hz, dfs ? "preset rate" : "RCG",
	    clock_select, sampling, source_hz / want);
	return true;
}

/* ---- the UART ------------------------------------------------------------------------------------------------ */

/* The engine's own registers, read only while it is clocked: a UART's, at rest */
static bool
engine_ready(void)
{
	uint32_t revision = rd(SE(GENI_FW_REVISION_RO));

	say("bt: GENI_FW_REVISION_RO %#x (protocol %u), the wrapper's version %#x\n", revision, (revision >> 8) & 0xff, rd(qup + QUP_HW_VER));
	if (((revision >> 8) & 0xff) != 2) {
		say("bt: serial engine %u runs no UART (protocol 2): left alone\n", chip->engine);
		return false;
	}
	if ((rd(SE(SE_GENI_STATUS)) & 0x1001) || (rd(SE(GENI_IF_DISABLE_RO)) & 1)) {
		say("bt: serial engine %u is busy or its FIFO interface is off: left alone\n", chip->engine);
		return false;
	}
	return true;
}

static bool
uart_init(bool flow)
{
	uint32_t tx_depth = (rd(SE(SE_HW_PARAM_0)) >> 16) & 0x3f, rx_depth = (rd(SE(SE_HW_PARAM_1)) >> 16) & 0x3f;
	uint32_t divider = source_hz / (baud * sampling);

	if (tx_depth < 4 || rx_depth < 4 || ((rd(SE(SE_HW_PARAM_0)) >> 24) & 0x3f) != 32) {
		say("bt: unexpected FIFOs %#x %#x\n", rd(SE(SE_HW_PARAM_0)), rd(SE(SE_HW_PARAM_1)));
		return false;
	}
	gpio_configure(chip->cts, PIN_FUNCTION_UART, PULL_NONE, 2, false);       /* dt: qupv3_se7_ctsrx, _rts, _tx (se3: the same) */
	gpio_configure(chip->rfr, PIN_FUNCTION_UART, PULL_DOWN, 2, false);
	gpio_configure(chip->tx, PIN_FUNCTION_UART, PULL_UP, 2, false);
	gpio_configure(chip->rx, PIN_FUNCTION_UART, PULL_NONE, 2, false);
	pins_changed = true;
	uart_changed = true;
	saved_clk_sel = rd(SE(SE_GENI_CLK_SEL));
	/* geni_se_init(): FIFO mode, every interrupt cleared, the engine's defaults */
	wr(SE(SE_GSI_EVENT_EN), 0);
	wr(SE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
	wr(SE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	wr(SE(SE_DMA_TX_IRQ_CLR), 0xffffffff);
	wr(SE(SE_DMA_RX_IRQ_CLR), 0xffffffff);
	wr(SE(GENI_CGC_CTRL), rd(SE(GENI_CGC_CTRL)) | 0x7f);
	wr(SE(SE_DMA_GENERAL_CFG), rd(SE(SE_DMA_GENERAL_CFG)) | 0xf);
	wr(SE(GENI_OUTPUT_CTRL), 0x7f);
	wr(SE(GENI_FORCE_DEFAULT), 1);
	wr(SE(SE_IRQ_EN), 0xf);
	wr(SE(SE_GENI_DMA_MODE_EN), rd(SE(SE_GENI_DMA_MODE_EN)) & ~1u);
	wr(SE(SE_GENI_RX_WATERMARK), UART_RX_WM);
	wr(SE(SE_GENI_RX_RFR_WATERMARK), rx_depth - 2);
	wr(SE(SE_GENI_TX_WATERMARK), 0);                /* (0: no TX watermark interrupt) */
	wr(SE(SE_GENI_M_IRQ_EN), 0x7fc0007f & ~(1u << 30));
	wr(SE(SE_GENI_S_IRQ_EN), 0x7fc0007f);
	/* 8N1, the line's flow by CTS and RFR, a read ended after 16 characters' silence (qcom_geni_serial.c) */
	wr(SE(SE_UART_LOOPBACK_CFG), 0);
	wr(SE(SE_UART_TX_TRANS_CFG), flow ? 0 : 2);
	wr(SE(SE_UART_TX_WORD_LEN), 8);
	wr(SE(SE_UART_TX_STOP_BIT_LEN), 0);
	wr(SE(SE_UART_RX_TRANS_CFG), 0);
	wr(SE(SE_UART_RX_WORD_LEN), 8);
	wr(SE(SE_UART_RX_STALE_CNT), 10 * 16);
	wr(SE(SE_UART_TX_PARITY_CFG), 0);
	wr(SE(SE_UART_RX_PARITY_CFG), 0);
	wr(SE(SE_UART_MANUAL_RFR), 0);
	/* geni_se_config_packing(8 bits, 4 a word, least significant first) */
	wr(SE(SE_GENI_TX_PACKING_CFG0), 0x4380e);
	wr(SE(SE_GENI_TX_PACKING_CFG1), 0xc3e0e);
	wr(SE(SE_GENI_RX_PACKING_CFG0), 0x4380e);
	wr(SE(SE_GENI_RX_PACKING_CFG1), 0xc3e0e);
	wr(SE(SE_GENI_BYTE_GRAN), 0);
	wr(SE(SE_GENI_CLK_SEL), clock_select & 7);
	wr(SE(GENI_SER_M_CLK_CFG), divider << 4 | 1);
	wr(SE(GENI_SER_S_CLK_CFG), divider << 4 | 1);
	wr(SE(SE_GENI_S_CMD0), UART_START);             /* reading from here on */
	say("bt: UART %u 8N1, %s, FIFOs %u and %u words, reading\n", baud, flow ? "CTS/RFR" : "no flow control", tx_depth, rx_depth);
	return true;
}

/* What the engine and its lines say, for the log */
static void
uart_say(const char *when)
{
	say("bt: %s: M_IRQ %#x S_IRQ %#x TX FIFO %#x RX FIFO %#x status %#x; lines CTS %u RFR %u TX %u RX %u; SW_CTRL %u\n", when,
	    rd(SE(SE_GENI_M_IRQ_STATUS)), rd(SE(SE_GENI_S_IRQ_STATUS)), rd(SE(SE_GENI_TX_FIFO_STATUS)), rd(SE(SE_GENI_RX_FIFO_STATUS)),
	    rd(SE(SE_GENI_STATUS)), gpio_get(chip->cts), gpio_get(chip->rfr), gpio_get(chip->tx), gpio_get(chip->rx), sw_ctrl());
}

/* A transmit that went wrong part way: the command cancelled (aborted if it will not be), the engine at rest after */
static bool
transmit_failed(void)
{
	wr(SE(SE_GENI_M_CMD_CTRL), 1u << 2);
	for (unsigned i = 0; i < 100 && !(rd(SE(SE_GENI_M_IRQ_STATUS)) & M_CMD_CANCEL); i++) {
		sleep_us(10);
	}
	if (!(rd(SE(SE_GENI_M_IRQ_STATUS)) & M_CMD_CANCEL)) {
		wr(SE(SE_GENI_M_CMD_CTRL), 1u << 1);
		for (unsigned i = 0; i < 100 && !(rd(SE(SE_GENI_M_IRQ_STATUS)) & M_CMD_ABORT); i++) {
			sleep_us(10);
		}
	}
	wr(SE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
	return false;
}

/* LENGTH bytes out, a word at a time as the FIFO has room, done when the engine says so */
static bool
transmit(const uint8_t *bytes, unsigned length)
{
	uint32_t depth = (rd(SE(SE_HW_PARAM_0)) >> 16) & 0x3f;

	wr(SE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
	wr(SE(SE_UART_TX_TRANS_LEN), length);
	wr(SE(SE_GENI_M_CMD0), UART_START);
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		for (unsigned tries = 0; (rd(SE(SE_GENI_TX_FIFO_STATUS)) & 0xfffffff) >= depth; tries++) {
			if (tries >= 2000) {
				say("bt: the TX FIFO stays full (CTS %u)\n", gpio_get(chip->cts));
				return transmit_failed();
			}
			sleep_us(100);
		}
		wr(SE(SE_GENI_TX_FIFO), word);
	}
	/* (at 115200 baud a byte takes 87 us) */
	for (unsigned i = 0; i < 2000 + length; i++) {
		uint32_t status = rd(SE(SE_GENI_M_IRQ_STATUS));

		if (status & M_ERRORS) {
			say("bt: TX error %#x\n", status);
			return transmit_failed();
		}
		if (status & M_CMD_DONE) {
			wr(SE(SE_GENI_M_IRQ_CLEAR), status);
			return true;
		}
		sleep_us(100);
	}
	say("bt: TX not done (CTS %u)\n", gpio_get(chip->cts));
	return transmit_failed();
}

/*
 * Receiving. Before the controller is Darwin's the FIFO is looked at every 100 us; after, the thread waits on the
 * engine's interrupt -- masked by its handler, unmasked only while the thread waits -- or on a kick.
 */
static uint32_t rx_word;
static unsigned rx_left;
static bool irq_attached;
static volatile bool kicked;
static int rx_event;

static void
uart_interrupt(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);         /* (level-triggered: quiet until the thread has emptied the FIFO) */
	thread_wakeup((event_t)&rx_event);
}

static void
uart_kick(void)
{
	kicked = true;
	thread_wakeup((event_t)&rx_event);
}

static bool
rx_waiting(void)
{
	return (rd(SE(SE_GENI_RX_FIFO_STATUS)) & 0x1ffffff) != 0;
}

/* Until DEADLINE (us) at most: something in the FIFO, or (FIRST) a kick */
static void
rx_wait(uint64_t deadline, bool first)
{
	uint64_t now = now_us(), at;

	if (!irq_attached || leaving) {
		sleep_us(100);
		return;
	}
	if (now >= deadline) {
		return;
	}
	wr(SE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	wr(SE(SE_GENI_M_IRQ_CLEAR), 0xffffffff);
	nanoseconds_to_absolutetime((deadline - now) * 1000, &at);
	assert_wait_deadline((event_t)&rx_event, THREAD_UNINT, mach_absolute_time() + at);
	gic_v3_spi_unmask(chip->intid);
	if (rx_waiting() || (first && kicked)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

/* A byte from the controller: one the FIFO's last word still holds, else one that comes before DEADLINE (us) */
static bool
receive_byte(uint8_t *byte, uint64_t deadline, bool first)
{
	static unsigned said;

	for (unsigned tries = 0; tries < 1000000; tries++) {
		uint32_t irq, status, words;

		if (rx_left) {
			*byte = (uint8_t)rx_word;
			rx_word >>= 8;
			rx_left--;
			return true;
		}
		irq = rd(SE(SE_GENI_S_IRQ_STATUS));
		if (irq & S_ERRORS) {
			wr(SE(SE_GENI_S_IRQ_CLEAR), irq & S_ERRORS);
			if (said++ < 20) {
				say("bt: RX error %#x\n", irq);
			}
		}
		status = rd(SE(SE_GENI_RX_FIFO_STATUS));
		words = status & 0x1ffffff;
		if (words) {
			rx_left = 4;
			if (words == 1 && (status & (1u << 31))) {
				unsigned valid = (status >> 28) & 7;

				if (valid > 4) {
					(void)rd(SE(SE_GENI_RX_FIFO));  /* (taken out all the same: left there, it stops every read after it) */
					rx_left = 0;
					if (said++ < 20) {
						say("bt: the RX FIFO's last word said to hold %u bytes of 4: thrown away\n", valid);
					}
					continue;
				}
				rx_left = valid ? valid : 4;
			}
			rx_word = rd(SE(SE_GENI_RX_FIFO));
			continue;
		}
		if (first && kicked) {
			return false;
		}
		if (now_us() >= deadline) {
			return false;
		}
		rx_wait(deadline, first);
	}
	return false;
}

/*
 * Stop the read, empty the FIFO, start reading again: the next configuration starts clean. The read is cancelled and
 * the cancel waited for -- aborted if it stays active -- before the next is started (qcom_geni_serial.c's
 * stop_rx_fifo): one started over a read still going is refused (S_CMD_OVERRUN) and nothing is read after it.
 */
#define S_CMD_CANCEL            (1u << 4)
#define S_CMD_ABORT             (1u << 5)
#define S_GENI_CMD_ACTIVE       (1u << 12)

static void
uart_stop_rx(void)
{
	wr(SE(SE_GENI_S_CMD_CTRL), 1u << 2);    /* cancel */
	for (unsigned i = 0; i < 1000 && !(rd(SE(SE_GENI_S_IRQ_STATUS)) & S_CMD_CANCEL); i++) {
		sleep_us(10);
	}
	if (rd(SE(SE_GENI_STATUS)) & S_GENI_CMD_ACTIVE) {
		wr(SE(SE_GENI_S_CMD_CTRL), 1u << 1);    /* abort */
		for (unsigned i = 0; i < 1000 && !(rd(SE(SE_GENI_S_IRQ_STATUS)) & S_CMD_ABORT); i++) {
			sleep_us(10);
		}
	}
	for (unsigned i = 0; i < 256 && rx_waiting(); i++) {
		(void)rd(SE(SE_GENI_RX_FIFO));
	}
	wr(SE(SE_GENI_S_IRQ_CLEAR), 0xffffffff);
	rx_word = 0;
	rx_left = 0;
	if (rd(SE(SE_GENI_STATUS)) & S_GENI_CMD_ACTIVE) {
		say("bt: the UART's read stays active after cancel and abort (status %#x)\n", rd(SE(SE_GENI_STATUS)));
	}
}

static void
uart_restart_rx(void)
{
	uart_stop_rx();
	wr(SE(SE_GENI_S_CMD0), UART_START);
}

/* The engine's divider for RATE, from its clock as it is */
static void
uart_divide(uint32_t rate)
{
	uint32_t divider = source_hz / (rate * sampling);

	wr(SE(SE_GENI_CLK_SEL), clock_select & 7);
	wr(SE(GENI_SER_M_CLK_CFG), divider << 4 | 1);
	wr(SE(GENI_SER_S_CLK_CFG), divider << 4 | 1);
}

/*
 * The engine's own loopback (TX to RX, RFR to CTS), before the controller has power: whether the UART works at all, and
 * how fast it really is. The samples it takes for a bit are chosen by its wrapper's version, as Linux does (16 from 2.5
 * on, 32 before); the SM7125's says 2.7 and that phone's own driver counts 32 (msm_geni_serial.c, UART_OVERSAMPLING). At
 * half the speed the controller never answers: so the time the bytes take is measured, and the count put right by it.
 */
static void
uart_loopback(void)
{
	static const uint8_t probe[32] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c, 0x01, 0x02, 0x03 };
	const uint32_t should = (uint32_t)(10ull * sizeof(probe) * 1000000 / baud);     /* us: eight bits, a start, a stop */
	uint8_t back[sizeof(probe)];

	for (unsigned way = 0; way < 2; way++) {
		uint64_t began, deadline;
		uint32_t took = 0, other = sampling;
		unsigned got = 0;

		wr(SE(SE_UART_LOOPBACK_CFG), 3);
		sleep_us(1000);
		began = now_us();
		if (transmit(probe, sizeof(probe))) {
			took = (uint32_t)(now_us() - began);
			deadline = now_us() + 100000;
			while (got < sizeof(probe) && receive_byte(&back[got], deadline, false)) {
				got++;
			}
		}
		wr(SE(SE_UART_LOOPBACK_CFG), 0);
		say("bt: the UART's own loopback: %u of %u bytes back%s (%02x %02x %02x %02x ...), sent in %u us (%u at %u baud); "
		    "%u samples a bit\n", got, (unsigned)sizeof(probe),
		    got == sizeof(probe) && !memcmp(back, probe, sizeof(probe)) ? ", the same" : "", got > 0 ? back[0] : 0,
		    got > 1 ? back[1] : 0, got > 2 ? back[2] : 0, got > 3 ? back[3] : 0, took, should, baud, sampling);
		if (took > should + should / 2 && sampling == 16) {
			other = 32;
		} else if (took != 0 && took < should - should / 3 && sampling == 32) {
			other = 16;
		}
		uart_stop_rx();
		if (other != sampling) {
			say("bt: the engine takes %u samples a bit, not %u\n", other, sampling);
			sampling = other;
			uart_divide(baud);
			uart_restart_rx();
			continue;
		}
		uart_restart_rx();
		break;
	}
}

/* ---- H4 events ------------------------------------------------------------------------------------------------ */

static int controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms);
static uint8_t bringup_packet[BT_H4_MOST];
static unsigned log_packets, other_packets;

/*
 * One H4 event by DEADLINE (us) into EVENT (258 bytes), said in the log when SAID: its length; 0 none in time. Whole
 * packets are read (controller_receive: by the lengths their headers give, back in step after a stray byte); what is
 * not an event is passed over -- above all the controller's own log, ACL packets on handle 0x2edc (hci_qca.c's
 * QCA_DEBUG_HANDLE), which it sends from the moment it runs its patch until its logging is turned off.
 */
static int
receive_event(uint8_t *event, uint64_t deadline, bool said)
{
	for (;;) {
		uint64_t now = now_us();
		int n;

		if (now >= deadline) {
			return 0;
		}
		n = controller_receive(bringup_packet, sizeof(bringup_packet), (unsigned)((deadline - now + 999) / 1000));
		if (n == 0) {
			return 0;
		}
		if (n < 0) {
			continue;
		}
		if (bringup_packet[0] == BT_H4_EVENT) {
			if (n > 258) {
				continue;       /* (cannot be: an event's length is one byte) */
			}
			memcpy(event, bringup_packet, (size_t)n);
			break;
		}
		if (bringup_packet[0] == BT_H4_ACL && n >= 5 && bringup_packet[1] == 0xdc && bringup_packet[2] == 0x2e) {
			log_packets++;
			continue;
		}
		if (other_packets++ < 8) {
			say("bt: a packet of type %u, %d bytes, passed over while an event was waited for\n", bringup_packet[0], n);
		}
	}
	for (unsigned i = 0; said && i < (unsigned)event[2] + 3; i += 16) {
		char line[16 * 3 + 1];
		unsigned at = 0;

		for (unsigned j = i; j < (unsigned)event[2] + 3 && j < i + 16; j++) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", event[j]);
		}
		say("bt: event +%u: %s\n", i, line);
	}
	return event[2] + 3;
}

/* A command (H4, whole) sent, and the event that answers it waited for (ANSWERS says which is): true when it came */
static bool
command(const uint8_t *h4, unsigned length, bool (*answers)(const uint8_t *event, unsigned n, void *context), void *context,
    unsigned wait_ms, bool said)
{
	uint8_t event[258];
	uint64_t deadline;

	if (!transmit(h4, length)) {
		return false;
	}
	deadline = now_us() + wait_ms * 1000ull;
	for (unsigned n = 0; n < 32; n++) {
		int got = receive_event(event, deadline, said);

		if (got < 0) {
			return false;
		}
		if (got == 0) {
			break;
		}
		if (answers(event, (unsigned)got, context)) {
			return true;
		}
	}
	say("bt: no answer to command %02x%02x within %u ms\n", h4[2], h4[1], wait_ms);
	return false;
}

static bool
answers_reset(const uint8_t *event, unsigned n, __unused void *context)
{
	return n >= 7 && event[1] == 0x0e && event[4] == 0x03 && event[5] == 0x0c;
}

static bool
answers_version(const uint8_t *event, unsigned n, void *context)
{
	return bt_qca_version_answer(event, n, (struct bt_qca_version *)context);
}

static bool
answers_config(const uint8_t *event, unsigned n, void *context)
{
	uint8_t code = 0xff;

	if (bt_qca_answer(event, n, BT_QCA_OPCODE, BT_QCA_PATCH_CONFIG, &code) == 0) {
		return false;
	}
	*(uint8_t *)context = code;
	return true;
}

static bool
answers_logging(const uint8_t *event, unsigned n, __unused void *context)
{
	return n >= 7 && event[1] == 0x0e && event[4] == (uint8_t)BT_QCA_LOGGING_OPCODE &&
	       event[5] == (uint8_t)(BT_QCA_LOGGING_OPCODE >> 8);
}

/*
 * The UART at 3.2 Mbit/s from the version on (bt_baud=115200: not), as Linux's hci_qca.c (qca_set_speed) has it for the
 * WCN6750: the controller told (0xfc48, the speed's number), the host's RFR line held "not ready" while the speed
 * changes so that nothing comes at the old one, the command sent whole and 10 ms given, then the engine's clock and
 * divider for the new speed; the version asked again at it. The NVM is then given the same speed (tag 17).
 */
static bool answers_version(const uint8_t *event, unsigned n, void *context);
static bool command(const uint8_t *h4, unsigned length, bool (*answers)(const uint8_t *event, unsigned n, void *context),
    void *context, unsigned wait_ms, bool said);

static bool
speed_up(uint32_t rate)
{
	static const uint8_t getver[] = { 1, 0x00, 0xfc, 1, BT_QCA_VERSION_REQUEST };
	uint8_t speed[5] = { 1, (uint8_t)BT_QCA_BAUD_OPCODE, (uint8_t)(BT_QCA_BAUD_OPCODE >> 8), 1, BT_QCA_BAUD_3200000 };
	struct bt_qca_version v = { 0 };

	if (rate != 3200000) {
		say("bt: bt_baud=%u: only 3200000 is known here; staying at %u\n", rate, baud);
		return true;
	}
	wr(SE(SE_UART_MANUAL_RFR), SE_MANUAL_RFR_EN | SE_RFR_NOT_READY);
	if (!transmit(speed, sizeof(speed))) {
		wr(SE(SE_UART_MANUAL_RFR), 0);
		return false;
	}
	bt_sleep_ms(10);
	baud = rate;
	if (!(dfs ? preset_for(rate) : rcg_set_for(rate))) {
		return false;
	}
	uart_divide(rate);
	uart_restart_rx();
	wr(SE(SE_UART_MANUAL_RFR), 0);
	if (chip->wcn3990) {
		uint8_t event[258];

		/* (its vendor event for the change, at the new speed: hci_qca.c's QCA_DROP_VENDOR_EVENT, 100 ms) */
		if (receive_event(event, now_us() + 100000, true) == 0) {
			say("bt: no word of the controller's that it changed its speed (going on)\n");
		}
	}
	say("bt: the UART at %u (the engine at %u Hz, divider %u); the version asked again\n", rate, source_hz,
	    source_hz / (rate * sampling));
	return command(getver, sizeof(getver), answers_version, &v, 1000, false);
}

/* ---- the firmware -------------------------------------------------------------------------------------------- */

/* The controller's answer to segment NUMBER: true when it took it (other events passed over, 2 s at most) */
static bool
wait_segment(uint32_t number)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + 2000000;

	for (unsigned n = 0; n < 16; n++) {
		int length = receive_event(event, deadline, false), answer;

		if (length <= 0) {
			break;
		}
		if ((answer = bt_qca_segment_answer(event, (unsigned)length)) != 0) {
			if (answer < 0) {
				say("bt: segment %u refused\n", number);
				(void)receive_event(event, now_us(), true);
			}
			return answer > 0;
		}
		say("bt: an event (%02x, %u bytes) while a segment's answer was waited for\n", event[1], (unsigned)length);
	}
	say("bt: segment %u: no answer within 2 s\n", number);
	return false;
}

/* DATA (SIZE bytes, called NAME) sent to the controller in segments: true when all were taken */
static bool
download(const char *name, const uint8_t *data, uint64_t size)
{
	static uint8_t segment[BT_QCA_COMMAND_MOST];
	struct bt_qca_file f = bt_qca_identify(data, size > 0xffffffffu ? 0 : (uint32_t)size);
	uint32_t count;
	uint64_t began = now_us();

	if (f.kind == BT_QCA_NOT_ONE) {
		say("bt: fw/%s (%llu bytes) is neither a TLV file nor an ELF one\n", name, (unsigned long long)size);
		return false;
	}
	count = bt_qca_segments((uint32_t)size);
	say("bt: sending fw/%s: %s, %llu bytes in %u segments (answers: %s)\n", name, f.kind == BT_QCA_PATCH ? "a TLV patch" :
	    f.kind == BT_QCA_NVM ? "a TLV configuration" : "an ELF patch", (unsigned long long)size, count,
	    f.mode == BT_QCA_ANSWERS_ALL ? "every segment" : f.mode == BT_QCA_NO_EITHER ? "the last segment" : "some");
	for (uint32_t i = 0; i < count; i++) {
		unsigned n = bt_qca_segment(segment, sizeof(segment), data, (uint32_t)size, i);

		if (n == 0 || !transmit(segment, n)) {
			say("bt: segment %u of fw/%s not sent\n", i, name);
			return false;
		}
		if (bt_qca_answered(f.mode, (uint32_t)size, i) && !wait_segment(i)) {
			return false;
		}
	}
	say("bt: fw/%s taken (%llu ms)\n", name, (unsigned long long)(now_us() - began) / 1000);
	return true;
}

/* Darwin's address for the controller: the loader's /chosen mac-address-bluetooth0 (MobileGestalt's), if there */
static bool
darwin_address(uint8_t address[6])
{
	DTEntry chosen;
	const void *value;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) != kSuccess || size < 6) {
		return false;
	}
	memcpy(address, value, 6);
	return (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) != 0;
}

static uint8_t nvm[16384];

/*
 * bt_nvm=N: 1 (the default) the NVM made fit (bt_qca_nvm_fit); 2 the same with its deep sleep (tag 27) left as the
 * phone's file has it; 0 no NVM at all, the controller on its patch's defaults -- for finding what of the controller's
 * configuration the Wi-Fi of the same chip minds.
 */
static int nvm_mode = 1;

/* The patch configuration, the patch, the NVM made fit, the controller's logging off, HCI_Reset (a WCN3990: patch, NVM, reset) */
static bool
firmware(const struct bt_qca_version *v)
{
	static const uint8_t reset[] = { 1, 0x03, 0x0c, 0 };
	static const uint8_t config[] = { BT_QCA_PATCH_CONFIG, 0x01, 0, 0, 0 };
	static const uint8_t logging[] = { 0x14, 0x00 };
	uint8_t command_bytes[16], digits = bt_qca_rom_digits(v), code = 0xff, address[6];
	char patch_name[24], nvm_name[24], said[320];
	const uint8_t *data;
	uint64_t size = 0;
	unsigned n;
	int changed;

	snprintf(patch_name, sizeof(patch_name), "%s%02x.%s", chip->patch, digits, chip->kind);
	snprintf(nvm_name, sizeof(nvm_name), "%s%02x.bin", chip->nvm, digits);
	/* bt_nvm_file=NAME: another NVM of fw/ in its place (a bisection of what of it the Wi-Fi of the same chip minds) */
	{
		char other[sizeof(nvm_name)];

		if (PE_parse_boot_arg_str("bt_nvm_file", other, sizeof(other)) && other[0] != 0) {
			strlcpy(nvm_name, other, sizeof(nvm_name));
			say("bt: bt_nvm_file: fw/%s in place of the NVM\n", nvm_name);
		}
	}
	if ((data = darwin_image_file("fw", patch_name, &size, NULL)) == NULL && chip->other_kind != NULL) {
		snprintf(patch_name, sizeof(patch_name), "%s%02x.%s", chip->patch, digits, chip->other_kind);
		data = darwin_image_file("fw", patch_name, &size, NULL);
	}
	if (data == NULL) {
		say("bt: no fw/%s in the small image: the phone's /vendor/bt_firmware/image/ into %s\n", patch_name, chip->files_to);
		return false;
	}
	if (!chip->wcn3990) {
		n = bt_qca_command(command_bytes, sizeof(command_bytes), BT_QCA_OPCODE, config, sizeof(config));
		if (!command(command_bytes, n, answers_config, &code, 2000, true) || code != 0) {
			say("bt: the patch configuration was not taken (%#x)\n", code);
			return false;
		}
	}
	if (!download(patch_name, data, size)) {
		return false;
	}
	bt_sleep_ms(10);                                /* (btqca.c: time to be ready for the NVM) */
	if (nvm_mode == 0) {
		say("bt: bt_nvm=0: no NVM sent\n");
		goto logging;
	}
	if ((data = darwin_image_file("fw", nvm_name, &size, NULL)) == NULL || size > sizeof(nvm)) {
		say("bt: no fw/%s in the small image (or more than %u bytes)\n", nvm_name, (unsigned)sizeof(nvm));
		return false;
	}
	memcpy(nvm, data, (size_t)size);
	changed = bt_qca_nvm_fit(nvm, (uint32_t)size, baud == 3200000 ? BT_QCA_BAUD_3200000 : BT_QCA_BAUD_115200,
	    darwin_address(address) ? address : NULL, said, sizeof(said),
	    (nvm_mode == 2 ? BT_QCA_NVM_KEEP_DEEP_SLEEP : 0) | (chip->wcn3990 ? BT_QCA_NVM_SPEED_THIRD : 0));
	if (changed < 0) {
		say("bt: fw/%s is no NVM this driver understands\n", nvm_name);
		return false;
	}
	say("bt: fw/%s made fit for this host: %d tags changed: %s\n", nvm_name, changed, said);
	if (!download(nvm_name, nvm, size)) {
		return false;
	}
logging:
	if (!chip->wcn3990) {
		n = bt_qca_command(command_bytes, sizeof(command_bytes), BT_QCA_LOGGING_OPCODE, logging, sizeof(logging));
		if (!command(command_bytes, n, answers_logging, NULL, 2000, true)) {
			say("bt: the controller's logging not turned off (going on)\n");
		}
	}
	say("bt: %u packets of the controller's own log passed over until now\n", log_packets);
	say("bt: HCI_Reset after the firmware\n");
	return command(reset, sizeof(reset), answers_reset, NULL, 2000, true);
}

/* ---- handed to Darwin ---------------------------------------------------------------------------------------- */

/* Once a packet has gone out in part the controller's framing is lost: nothing more is sent (Bluetooth stops) */
static bool tx_lost;

static int
controller_send(const uint8_t *h4, unsigned length)
{
	if (tx_lost) {
		return EIO;
	}
	if (!transmit(h4, length)) {
		tx_lost = true;
		say("bt: a packet of %u bytes went out in part, or not at all: the controller is sent nothing more\n", length);
		return EIO;
	}
	return 0;
}

/* Out of step: what is left and what comes until the line is quiet for 5 ms (50 ms at most) thrown away. -1 */
static int
out_of_step(void)
{
	unsigned dropped = rx_left;
	uint64_t until = now_us() + 50000;
	uint8_t byte;

	rx_left = 0;
	while (dropped < 65536 && now_us() < until && receive_byte(&byte, now_us() + 5000 < until ? now_us() + 5000 : until, false)) {
		dropped++;
	}
	say("bt: %u bytes thrown away to be in step again\n", dropped);
	return -1;
}

/*
 * Qualcomm's in-band sleep (hci_qca.c), one byte each between packets: the controller's SLEEP_IND (0xfe) says its side
 * of the line goes to sleep; to send again it says WAKE_IND (0xfd) and waits for the host's WAKE_ACK (0xfc) -- without
 * that answer it says it again and sends nothing. The WCN6750's patch speaks it whatever its NVM's tag 17 says. This
 * host answers, and never puts its own side to sleep (it sends no SLEEP_IND of its own), so the controller never waits
 * for a WAKE_IND before it listens.
 */
#define IBS_SLEEP_IND           0xfe
#define IBS_WAKE_IND            0xfd
#define IBS_WAKE_ACK            0xfc
static unsigned ibs_sleeps, ibs_wakes;

static bool
in_band_sleep(uint8_t byte)
{
	static const uint8_t ack = IBS_WAKE_ACK;

	switch (byte) {
	case IBS_SLEEP_IND:
		if (ibs_sleeps++ < 3 || ibs_sleeps % 1000 == 0) {
			say("bt: the controller's SLEEP_IND (%u so far, %u WAKE_INDs answered)\n", ibs_sleeps, ibs_wakes);
		}
		return true;
	case IBS_WAKE_IND:
		ibs_wakes++;
		if (!transmit(&ack, 1)) {
			say("bt: the WAKE_ACK to the controller's WAKE_IND did not go out\n");
		}
		return true;
	case IBS_WAKE_ACK:
		return true;
	default:
		return false;
	}
}

static int
controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t first = now_us() + wait_ms * 1000ull, deadline;
	unsigned have, length, header;

again:
	deadline = first;
	length = 0;
	do {
		if (room < 5 || !receive_byte(&h4[0], deadline, true)) {
			kicked = false;
			return 0;
		}
	} while (in_band_sleep(h4[0]));
	have = 1;
	header = h4[0] == BT_H4_EVENT ? 3 : h4[0] == BT_H4_SCO ? 4 : h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO ? 5 : 0;
	if (header == 0) {
		say("bt: a byte %#x from the controller where a packet was to begin\n", h4[0]);
		return out_of_step();
	}
	deadline = now_us() + 200000;
	while (have < header || have < (length = bt_h4_length(h4, have))) {
		if (length > room) {
			say("bt: a packet of %u bytes from the controller, room for %u\n", length, room);
			return out_of_step();
		}
		if (!receive_byte(&h4[have], deadline, false)) {
			say("bt: a packet from the controller cut short after %u bytes\n", have);
			return out_of_step();
		}
		have++;
	}
	/* (a WCN3990's log goes on after its bring-up -- receive_event() counts it until then --: none of Darwin's business) */
	if (chip->wcn3990 && irq_attached && h4[0] == BT_H4_ACL && h4[1] == 0xdc && h4[2] == 0x2e) {
		if (log_packets++ % 10000 == 0) {
			say("bt: %u packets of the controller's own log passed over\n", log_packets);
		}
		goto again;
	}
	return (int)have;
}

static struct board_bt_controller controller = {        /* (its name is chip's: darwin_bt_wcn6750_init) */
	.send = controller_send, .receive = controller_receive, .kick = uart_kick,
};

/* ---- bring-up ------------------------------------------------------------------------------------------------ */

/*
 * A WCN3990 switched on or off: PULSE at RATE on the line, CTS not looked at and the host's RFR "not ready" the while
 * (hci_qca.c, qca_send_power_pulse); then the time it gives the controller to start (100 ms) or stop (10).
 */
#define PULSE_OFF               0xc0            /* at 2400 baud */
#define PULSE_ON                0xfc            /* at 115200 */

static bool
power_pulse(uint8_t pulse, uint32_t rate, unsigned then_ms)
{
	bool sent;

	uart_stop_rx();
	wr(SE(SE_UART_TX_TRANS_CFG), 2);
	wr(SE(SE_UART_MANUAL_RFR), SE_MANUAL_RFR_EN | SE_RFR_NOT_READY);
	uart_divide(rate);
	sent = transmit(&pulse, 1);
	bt_sleep_ms(then_ms);
	return sent;
}

static bool pulsed;                     /* a WCN3990 was switched on: it is switched off again */

/*
 * A WCN3990 made to start anew: off, on, START_MS for its ROM (Linux: 100), then the line's flow control as it is from there
 * on (Linux opens its port again)
 */
static bool
wcn3990_start(unsigned start_ms)
{
	bool off = power_pulse(PULSE_OFF, 2400, 10), on;

	pulsed = true;
	on = power_pulse(PULSE_ON, BAUD_START, start_ms);
	if (!off || !on) {
		say("bt: the byte that switches the controller %s did not go out\n", !off ? "off" : "on");
		return false;
	}
	wr(SE(SE_UART_TX_TRANS_CFG), 0);
	wr(SE(SE_UART_MANUAL_RFR), 0);
	return true;
}

/* Back as things were found, as far as this driver changed them; the supplies stay on (the Wi-Fi's and FM's too) */
static void
power_down(void)
{
	if (irq_attached) {
		gic_v3_spi_detach(chip->intid);
		irq_attached = false;
	}
	if (en_changed) {
		gpio_set((unsigned)chip->bt_en, false);
		say("bt: BT_EN low\n");
	}
	if (pulsed) {
		pulsed = false;
		wr(SE(SE_GENI_M_CMD_CTRL), 1u << 1);    /* (what the thread was sending, should it have been) */
		for (unsigned i = 0; i < 1000 && (rd(SE(SE_GENI_STATUS)) & 1); i++) {
			sleep_us(10);
		}
		say("bt: the controller switched off%s\n", power_pulse(PULSE_OFF, 2400, 10) ? "" : ": the byte for it did not go out");
	}
	if (uart_changed) {
		wr(SE(SE_GENI_M_CMD_CTRL), 1u << 1);    /* abort both */
		wr(SE(SE_GENI_S_CMD_CTRL), 1u << 1);
		for (unsigned i = 0; i < 1000 && (rd(SE(SE_GENI_STATUS)) & 0x1001); i++) {
			sleep_us(10);
		}
		wr(SE(SE_GENI_M_IRQ_EN), 0);
		wr(SE(SE_GENI_S_IRQ_EN), 0);
		wr(SE(SE_IRQ_EN), 0);
		wr(SE(SE_GENI_CLK_SEL), saved_clk_sel);
		uart_changed = false;
	}
	if (rcg_changed) {
		for (unsigned i = 1; i < 5; i++) {
			wr(RCG(4 * i), saved_rcg[i]);
		}
		wr(RCG(RCG_CMD), saved_rcg[0] | 1);
		rcg_changed = false;
	}
	if (pins_changed) {
		unsigned pins[6];

		(void)pins_of(pins);
		for (unsigned i = 0; i < 4; i++) {      /* (BT_EN stays an output, low) */
			wr(GPIO_CFG(pins[i]), saved_pins[i]);
		}
		pins_changed = false;
	}
	(void)darwin_cc_undo(&gcc_votes);
}

/* What is there, nothing written */
static bool
look(uint32_t addresses[SUPPLIES_MOST + 1])
{
	unsigned pins[6], count = pins_of(pins);

	for (unsigned i = 0; i < count; i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i]));

		saved_pins[i] = cfg;
		say("bt: gpio%u: configuration %#x (function %u, pull %u, %u mA, %s), reads %u\n", pins[i], cfg, (cfg >> 2) & 15, cfg & 3,
		    (((cfg >> 6) & 7) + 1) * 2, cfg & (1u << 9) ? (rd(GPIO_IO(pins[i])) & 2 ? "drives high" : "drives low") : "an input",
		    gpio_get(pins[i]));
	}
	clocks_say(true);
	if (branch_on(GCC(chip->clock), 1) && branch_on(GCC(CBCR_S_AHB), 1) && branch_on(GCC(CBCR_M_AHB), 1)) {
		say("bt: serial engine %u is clocked: GENI_FW_REVISION_RO %#x, status %#x\n", chip->engine, rd(SE(GENI_FW_REVISION_RO)),
		    rd(SE(SE_GENI_STATUS)));
	} else {
		say("bt: serial engine %u's clocks are off: its registers are read once they are on\n", chip->engine);
	}
	return supplies_known(addresses);
}

static const uint8_t getver[] = { 1, 0x00, 0xfc, 1, BT_QCA_VERSION_REQUEST };

/*
 * A WCN3990's version, the chip started from nothing each time (Linux tries three times): its supplies off and on, its two
 * bytes, the question put twice (a byte of the line's rising before it can be taken for a packet's first). From the second
 * attempt on with more switched on than Linux does (more_on()), and the last three once the Wi-Fi is up, when the modem
 * holds the chip's supplies and its clock itself; the very last without the CTS line.
 */
#define WCN3990_ATTEMPTS        6

static bool
wcn3990_version(const uint32_t addresses[SUPPLIES_MOST + 1], struct bt_qca_version *v)
{
	for (unsigned attempt = 1; attempt <= WCN3990_ATTEMPTS && !leaving; attempt++) {
		bool flow = attempt < WCN3990_ATTEMPTS;
		unsigned start_ms = attempt <= 2 ? 100 : 300;

		if (attempt == 4) {
			say("bt: no answer: tried again once the Wi-Fi is up\n");
			for (unsigned s = 0; s < 120 && !darwin_wifi_supplies_voted() && !leaving; s++) {
				bt_sleep_ms(1000);
			}
			bt_sleep_ms(15000);
			pmic_look("Wi-Fi up");
		}
		if (attempt > 1) {
			say("bt: no answer: attempt %u, %u ms for the ROM%s\n", attempt, start_ms, flow ? "" : ", without flow control");
			(void)power_pulse(PULSE_OFF, 2400, 10);
			uart_say("the byte off sent");
			if (supplies_off(addresses) && !supplies_on(addresses)) {
				return false;
			}
			if (attempt == 2 || attempt == 3) {
				more_on(attempt == 2);
			}
		}
		if (attempt <= 3) {
			pmic_look(attempt == 1 ? "first start" : attempt == 2 ? "all clocks" : "more supplies");
		}
		if (!wcn3990_start(start_ms)) {
			return false;
		}
		uart_say("powered");
		if (!flow) {
			wr(SE(SE_UART_TX_TRANS_CFG), 2);
		}
		/* what the lines did while the controller came up (a break, a stray byte) out of the FIFO (Linux reopens the port) */
		uart_restart_rx();
		for (unsigned asked = 0; asked < 2; asked++) {
			say("bt: asking the controller's version (EDL_PATCH_GETVER)\n");
			if (command(getver, sizeof(getver), answers_version, v, 600, true)) {
				uart_say("answered");
				return true;
			}
		}
		uart_say("no answer");
	}
	return false;
}

static void
bt_thread(__unused void *argument, __unused wait_result_t result)
{
	uint32_t addresses[SUPPLIES_MOST + 1];
	struct bt_qca_version v = { 0 };
	int fw = 1;
	bool answered = false;

	PE_parse_boot_argn("bt_fw", &fw, sizeof(fw));
	PE_parse_boot_argn("bt_nvm", &nvm_mode, sizeof(nvm_mode));
	{
		const struct darwin_board *board = darwin_board();

		se = ml_io_map(chip->serial_engine != 0 ? chip->serial_engine : board->bt_wcn6750.serial_engine, SE_SIZE);
		qup = ml_io_map(chip->wrapper != 0 ? chip->wrapper : board->bt_wcn6750.wrapper, QUP_SIZE);
		gcc = ml_io_map(board->clocks.gcc, GCC_SIZE);
		tlmm = ml_io_map(chip->tile != 0 ? chip->tile : board->pins.tlmm, TLMM_SIZE);
		cmd_db = ml_io_map_wcomb(board->rpmh.cmd_db, CMD_DB_SIZE);
		rsc = ml_io_map(board->rpmh.rsc, RSC_SIZE);
	}
	if (!se || !qup || !gcc || !tlmm || !cmd_db || !rsc) {
		say("bt: a block could not be mapped\n");
		goto done;
	}
	if (!look(addresses) || level == -1) {
		goto done;
	}
	/* the controller held in reset while the UART is set up and tried on its own (a WCN3990: off until it is told) */
	if (chip->bt_en != PIN_NONE) {
		gpio_set((unsigned)chip->bt_en, false);
		gpio_configure((unsigned)chip->bt_en, 0, PULL_DOWN, 2, true);   /* dt: bt_en_sleep, output low, pulled down */
		/* (SW_CTRL is the controller's to drive and left as the firmware has it: an input pulled down, as Android's
		 * pinctrl and Linux's sc7280 boards have it. Without the pull it floats while the controller is in reset.) */
		gpio_configure((unsigned)chip->sw_ctrl, 0, PULL_DOWN, 2, false);
		en_changed = true;
	}
	if (chip->wcn3990) {
		(void)supplies_off(addresses);
	}
	if (!supplies_on(addresses)) {
		goto failed;
	}
	sampling = (rd(qup + QUP_HW_VER) >= 0x20050000) ? 16 : 32;     /* (halved from QUP 2.5 on: qcom_geni_serial.c) */
	if (!clocks_on() || !engine_ready() || !uart_init(true)) {
		goto failed;
	}
	uart_say("set up");
	uart_loopback();
	if (chip->wcn3990) {
		answered = wcn3990_version(addresses, &v);
	} else {
		/* hci_qca.c's qca_regulator_init(): BT_EN low, then high, 50 ms each */
		bt_sleep_ms(50);
		gpio_set((unsigned)chip->bt_en, true);
		bt_sleep_ms(50);
		say("bt: BT_EN high; SW_CTRL %u\n", sw_ctrl());
		uart_say("powered");
		/* what the lines did while the controller came up (a break, a stray byte) out of the FIFO (Linux reopens the port) */
		uart_restart_rx();
		/* the version, with the CTS line as Linux has it; then without, should the controller not answer */
		for (unsigned way = 0; way < 2 && !answered; way++) {
			if (way == 1) {
				say("bt: no answer with flow control: once more without it\n");
				wr(SE(SE_UART_TX_TRANS_CFG), 2);
				uart_restart_rx();
			}
			say("bt: asking the controller's version (EDL_PATCH_GETVER)\n");
			answered = command(getver, sizeof(getver), answers_version, &v, 1000, true);
			uart_say(answered ? "answered" : "no answer");
		}
	}
	if (!answered) {
		goto failed;
	}
	say("bt: product %#x, patch %#x, ROM %#x, SoC %#x: firmware files %02x\n", v.product, v.patch, v.rom, v.soc_id,
	    bt_qca_rom_digits(&v));
	{
		uint32_t rate = 3200000;

		/* the rest at Linux's speed, 3.2 Mbit/s (the patch in 0.8 s, not 15); bt_baud=115200 stays at the ROM's */
		(void)PE_parse_boot_argn("bt_baud", &rate, sizeof(rate));
		if (rate != 0 && rate != baud && level == 2) {
			if (!speed_up(rate)) {
				say("bt: no answer at %u: the controller is out of reach\n", rate);
				goto failed;
			}
		}
	}
	if (level < 2) {
		say("bt: identified (bt=1): powered down at the run's end\n");
		bt_state = 3;
		goto done;
	}
	if (fw) {
		if (!firmware(&v)) {
			say("bt: the firmware was not taken\n");
			goto failed;
		}
		say("bt: the controller runs the phone's firmware\n");
	} else {
		static const uint8_t reset[] = { 1, 0x03, 0x0c, 0 };

		if (!command(reset, sizeof(reset), answers_reset, NULL, 2000, true)) {
			goto failed;
		}
		say("bt: the controller runs its ROM (bt_fw=0)\n");
	}
	if (gic_v3_spi_attach(chip->intid, false, uart_interrupt, NULL) != KERN_SUCCESS) {
		say("bt: the UART's interrupt (%u) could not be had\n", chip->intid);
		goto failed;
	}
	gic_v3_spi_mask(chip->intid);                    /* (unmasked only while the thread waits) */
	irq_attached = true;
	{
		int error = board_bt_start(&controller);

		if (error != 0) {
			say("bt: not handed to Darwin (%d)\n", error);
			goto failed;
		}
	}
	say("bt: the controller is Darwin's from here on\n");
	bt_state = 2;
	goto done;
failed:
	say("bt: bring-up stopped; the controller powered down\n");
	power_down();
	bt_state = -1;
done:
	if (bt_state == 1) {
		bt_state = level == -1 ? 0 : -1;        /* (bt=-1 only looked; otherwise it stopped before it began) */
	}
	thread_terminate(current_thread());
}

void
darwin_bt_wcn6750_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("bt", &level, sizeof(level)) || (level != -1 && level != 1 && level != 2)) {
		level = 0;
		return;
	}
	if (darwin_is_miatoll()) {
		chip = &wcn3990;
	} else if (!darwin_board_has(DARWIN_HAS_BLUETOOTH_WCN6750)) {
		say("bt: bt=N is for a phone whose board.dts lists \"bluetooth-wcn6750\", and this is not one\n");
		level = 0;
		return;
	}
	controller.name = chip->name;
	bt_state = 1;
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		bt_state = -1;
	}
}

/* On the way back to the loader (the other processors stopped, interrupts off): the controller powered down */
void
darwin_bt_wcn6750_quiesce(void)
{
	if (level == 0 || se == 0) {
		return;
	}
	leaving = true;
	power_down();
}
