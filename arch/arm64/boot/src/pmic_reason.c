/* Part of the loader (included by loader.c, not compiled alone): the reason for a restart, left in the PMIC for the phone's own bootloader. */
/*
 * "Into fastboot" as Android's kernel says it to the bootloader: some bits of a PMIC register that outlives the reset
 * (qpnp-power-on.c, SOFT_RB_SPARE). Asked of the firmware (EfiResetPlatformSpecific) it works only where the UEFI is the
 * phone's own; under one brought along, whose reset takes no reason, the phone came up in Android. The arbiter's
 * registers are drivers/board/spmi.h's, version 5.
 */
#define PMIC32(address)         (*(volatile uint32_t *)(uintptr_t)(address))

/* what a transfer's status says once it is over; 0 if it never was */
static uint32_t
pmic_wait(uint64_t channel)
{
	for (unsigned i = 0; i < 2000; i++) {
		uint32_t status = PMIC32(channel + 0x08);

		if (status & 1) {
			return status;
		}
		BS->stall(1);
	}
	return 0;
}

static void
leave_fastboot_reason(void)
{
	uint32_t id = PLAT->reason.reg >> 8, reg = PLAT->reason.reg & 0xff, count, was, status;
	uint64_t observer, channel;
	int found = -1;

	if (PLAT->reason.core == 0 || PMIC32(PLAT->reason.core) >> 28 != 5) {
		return;
	}
	count = PMIC32(PLAT->reason.core + 4) & 0x7ff;
	for (uint32_t n = 0; n < count && n < 512; n++) {
		/* (the peripheral's channel this system may write through) */
		if ((PMIC32(PLAT->reason.core + 0x900 + 4 * n) >> 8 & 0xfff) == id && PMIC32(PLAT->reason.core + 0x900 + 4 * n) != 0 &&
		    (PMIC32(PLAT->reason.cnfg + 0x700 + 4 * n) & 7) == PLAT->reason.ee) {
			found = (int)n;
		}
	}
	if (found < 0) {
		print("restart reason: no channel of the PMIC's %x to write through\n", (uint64_t)id);
		return;
	}
	observer = PLAT->reason.observer + 0x10000ull * PLAT->reason.ee + 0x80ull * (uint32_t)found;
	channel = PLAT->reason.channels + 0x10000ull * (uint32_t)found;
	PMIC32(observer) = 1u << 27 | reg << 4;
	status = pmic_wait(observer);
	was = PMIC32(observer + 0x18) & 0xff;
	if (status != 1) {
		print("restart reason: PMIC %x not read (status %x)\n", (uint64_t)PLAT->reason.reg, (uint64_t)status);
		return;
	}
	PMIC32(channel + 0x10) = (was & ~(uint32_t)PLAT->reason.mask) | PLAT->reason.value;
	__asm__ volatile ("dsb sy");
	PMIC32(channel) = reg << 4;
	status = pmic_wait(channel);
	print("restart reason: PMIC %x: %x -> %x (status %x)\n", (uint64_t)PLAT->reason.reg, (uint64_t)was,
	    (uint64_t)((was & ~(uint32_t)PLAT->reason.mask) | PLAT->reason.value), (uint64_t)status);
}
