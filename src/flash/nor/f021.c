// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * Flash driver for the TI "F021" flash technology used in the Hercules
 * RM4x and TMS570LSxx Cortex-R4F microcontrollers.
 *
 * TI only supports programming these devices through the closed source
 * "F021 Flash API" library, running on the target. The register level
 * sequence it uses was reconstructed for this driver; see
 * contrib/loaders/flash/f021/NOTES.md for the details, including the
 * undocumented flash state machine (FSM) registers and the layout of the
 * TI OTP block that holds the per-device programming parameters.
 *
 * Supported: little-endian devices with the "FMC" flash controller
 * (RM41, RM42, RM44, RM46, RM48). Not supported: big-endian TMS570 parts
 * (same flash controller, but the loader and the BE-32 bus quirks are
 * untested) and devices with the L2FMC (RM57, TMS570LC43).
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "imp.h"
#include <helper/binarybuffer.h>
#include <helper/bits.h>
#include <helper/time_support.h>
#include <target/algorithm.h>
#include <target/arm.h>

/* Flash memory controller (FMC) */
#define FMC_BASE			0xfff87000
#define FMC_FRDCNTL			0x000	/* RWAIT[11:8] */
#define FMC_FSPRD			0x004	/* read margin control */
#define FMC_FBPROT			0x030	/* PROTL1DIS[0] */
#define FMC_FBSE			0x034	/* bank sector enable */
#define FMC_FMAC			0x050	/* BANK[2:0] */
#define FMC_FMSTAT			0x054
#define FMC_FEMU_DLSW			0x058
#define FMC_FEMU_DMSW			0x05c
#define FMC_FEMU_ECC			0x060
#define FMC_FEMU_ADDR			0x068
#define FMC_FLOCK			0x064	/* 0xaa55 unlocks the voltage registers */
#define FMC_FVREADCT			0x080
#define FMC_FVHVCT1			0x084
#define FMC_FVHVCT2			0x088
#define FMC_FVHVCT3			0x08c
#define FMC_FVNVCT			0x090
#define FMC_FVSLP			0x094
#define FMC_FVWLCT			0x098
#define FMC_FSEQPMP			0x0a8
#define FMC_FBSTROBES			0x100
#define FMC_FPSTROBES			0x104
#define FMC_FBMODE			0x108
#define FMC_FTCR			0x10c
#define FMC_FADDR			0x110
#define FMC_FWPWRITE0			0x120
#define FMC_FWPWRITE_ECC		0x140
#define FMC_FSM_COMMAND			0x20c
#define FMC_FSM_PE_OSU			0x210
#define FMC_FSM_VSTAT			0x214
#define FMC_FSM_PE_VSU			0x218
#define FMC_FSM_CMP_VSU			0x21c
#define FMC_FSM_EX_VAL			0x220
#define FMC_FSM_RD_H			0x224
#define FMC_FSM_P_OH			0x228
#define FMC_FSM_ERA_OH			0x22c
#define FMC_FSM_PE_VH			0x234
#define FMC_FSM_PRG_PW			0x240
#define FMC_FSM_ERA_PW			0x244
#define FMC_FSM_PRG_PUL			0x268
#define FMC_FSM_ERA_PUL			0x26c
#define FMC_FSM_STEP_SIZE		0x270
#define FMC_FSM_EC_STEP_HEIGHT		0x278
#define FMC_FSM_ST_MACHINE		0x27c
#define FMC_FSM_WR_ENA			0x288
#define FMC_FSM_SECTOR			0x2a4
#define FMC_FSM_EXECUTE			0x2b4
#define FMC_EEPROM_CONFIG		0x2b8	/* EWAIT[19:16] */
#define FMC_FSM_SECTOR1			0x2c0
#define FMC_FSM_SECTOR2			0x2c4
#define FMC_FCFG_BANK			0x400

#define FMSTAT_SLOCK			BIT(0)
#define FMSTAT_VOLTSTAT			BIT(3)
#define FMSTAT_CSTAT			BIT(4)
#define FMSTAT_INVDAT			BIT(5)
#define FMSTAT_BUSY			BIT(8)
#define FMSTAT_EV			BIT(10)
#define FMSTAT_PGV			BIT(12)
#define FMSTAT_ILA			BIT(14)
#define FMSTAT_ERR			(FMSTAT_SLOCK | FMSTAT_VOLTSTAT | FMSTAT_CSTAT | \
					 FMSTAT_INVDAT | FMSTAT_EV | FMSTAT_PGV | FMSTAT_ILA)

#define FSM_WR_ENA_ENABLE		5
#define FSM_WR_ENA_DISABLE		2
#define FSM_EXECUTE_GO			0x15

/* FSM commands */
#define FSM_CMD_PROGRAM			0x02
#define FSM_CMD_ERASE_SECTOR		0x06
#define FSM_CMD_CLEAR_STATUS		0x10

/*
 * TI OTP: one block per bank, at TI_OTP_BASE + bank * TI_OTP_BANK_STRIDE.
 * Offsets are relative to that.
 */
#define TI_OTP_BASE			0xf0080150
#define TI_OTP_BANK_STRIDE		0x2000
#define TI_OTP_WORDS			20
#define TI_OTP_SECTORS			0x08	/* NumberOfSectors[31:16] */
#define TI_OTP_TIMING			0x20	/* start of checksummed block */
#define TI_OTP_CSUM_HALFWORDS		22
#define TI_OTP_CHECKSUM			0x4c

/* system registers */
#define SYS_GHVSRC			0xffffff48
#define SYS_PLLCTL1			0xffffff70
#define SYS_PLLCTL2			0xffffff74
#define SYS_DEVID			0xfffffff0
#define DEVID_REV_MASK			0x000000f8

#define F021_EEPROM_BANK		7
#define F021_EEPROM_BASE		0xf0200000

#define F021_ERASE_TIMEOUT_MS		20000
#define F021_PROGRAM_TIMEOUT_MS		100

struct f021_family {
	uint32_t devid;
	const char *name;
	/* sector sizes of bank 0, in order; the last entry repeats */
	const uint32_t *bank0_sectors;
	unsigned int bank0_sectors_count;
	uint32_t eeprom_sector_size;
};

static const uint32_t f021_sectors_8k[] = {
	8 * 1024, 8 * 1024, 8 * 1024, 8 * 1024, 8 * 1024, 8 * 1024,
	8 * 1024, 8 * 1024, 8 * 1024, 8 * 1024, 8 * 1024, 8 * 1024,
	32 * 1024, 128 * 1024,
};

static const uint32_t f021_sectors_16k[] = {
	16 * 1024, 16 * 1024, 16 * 1024, 16 * 1024, 16 * 1024, 16 * 1024,
	32 * 1024, 128 * 1024,
};

static const uint32_t f021_sectors_32k[] = {
	32 * 1024, 32 * 1024, 32 * 1024, 32 * 1024, 128 * 1024,
};

static const struct f021_family f021_families[] = {
	{ 0x8048ad05, "RM41/RM42/TMS570LS04/03/02",
	  f021_sectors_8k, ARRAY_SIZE(f021_sectors_8k), 4 * 1024 },
	{ 0x8046ad05, "RM46/TMS570LS12/11/08",
	  f021_sectors_16k, ARRAY_SIZE(f021_sectors_16k), 16 * 1024 },
	{ 0x8052ad05, "RM44/TMS570LS09/07",
	  f021_sectors_16k, ARRAY_SIZE(f021_sectors_16k), 4 * 1024 },
	{ 0x802aad05, "RM48/TMS570LS31/21",
	  f021_sectors_32k, ARRAY_SIZE(f021_sectors_32k), 16 * 1024 },
};

#define F021_DEVID_L2FMC		0x8044ad05

struct f021_bank {
	bool probed;
	unsigned int fapi_bank;		/* 0, 1 or 7 */
	unsigned int row_width;		/* bytes per program operation */
	unsigned int oscin_mhz;
	unsigned int hclk_mhz;		/* 0: derive from clock registers */
	const struct f021_family *family;
	uint32_t devid;
};

/* see contrib/loaders/flash/f021/f021_write.S */
static const uint8_t f021_write_code[] = {
#include "../../../contrib/loaders/flash/f021/f021_write.inc"
};

/* FLASH_BANK_COMMAND_HANDLER: flash bank <name> f021 <base> <size> 0 0 <target> [oscin_mhz [hclk_mhz]] */
FLASH_BANK_COMMAND_HANDLER(f021_flash_bank_command)
{
	if (CMD_ARGC < 6 || CMD_ARGC > 8)
		return ERROR_COMMAND_SYNTAX_ERROR;

	struct f021_bank *info = calloc(1, sizeof(*info));
	if (!info) {
		LOG_ERROR("Out of memory");
		return ERROR_FAIL;
	}

	info->oscin_mhz = 16;
	if (CMD_ARGC >= 7)
		COMMAND_PARSE_NUMBER(uint, CMD_ARGV[6], info->oscin_mhz);
	if (CMD_ARGC >= 8)
		COMMAND_PARSE_NUMBER(uint, CMD_ARGV[7], info->hclk_mhz);

	if (bank->base == 0)
		info->fapi_bank = 0;
	else if (bank->base == F021_EEPROM_BASE)
		info->fapi_bank = F021_EEPROM_BANK;
	else
		info->fapi_bank = 1;

	bank->driver_priv = info;
	bank->default_padded_value = 0xff;
	bank->erased_value = 0xff;

	return ERROR_OK;
}

static int f021_read(struct target *target, uint32_t off, uint32_t *val)
{
	return target_read_u32(target, FMC_BASE + off, val);
}

static int f021_write_reg(struct target *target, uint32_t off, uint32_t val)
{
	return target_write_u32(target, FMC_BASE + off, val);
}

/* read-modify-write of bits [msb:lsb] */
static int f021_set_field(struct target *target, uint32_t off,
		unsigned int msb, unsigned int lsb, uint32_t val)
{
	uint32_t mask = GENMASK(msb, lsb);
	uint32_t reg;

	int retval = f021_read(target, off, &reg);
	if (retval != ERROR_OK)
		return retval;
	reg = (reg & ~mask) | ((val << lsb) & mask);
	return f021_write_reg(target, off, reg);
}

static int f021_fsm_cmd(struct target *target, uint32_t cmd)
{
	int retval = f021_write_reg(target, FMC_FSM_WR_ENA, FSM_WR_ENA_ENABLE);
	if (retval == ERROR_OK)
		retval = f021_set_field(target, FMC_FSM_COMMAND, 5, 0, cmd);
	if (retval == ERROR_OK)
		retval = target_write_u8(target, FMC_BASE + FMC_FSM_EXECUTE, FSM_EXECUTE_GO);
	if (retval == ERROR_OK)
		retval = f021_write_reg(target, FMC_FSM_WR_ENA, FSM_WR_ENA_DISABLE);
	return retval;
}

static int f021_wait_idle(struct target *target, unsigned int timeout_ms, uint32_t *fmstat)
{
	int64_t start = timeval_ms();

	for (;;) {
		int retval = f021_read(target, FMC_FMSTAT, fmstat);
		if (retval != ERROR_OK)
			return retval;
		if (!(*fmstat & FMSTAT_BUSY))
			return ERROR_OK;
		if (timeval_ms() - start > timeout_ms) {
			LOG_ERROR("F021 flash state machine timeout");
			return ERROR_FLASH_OPERATION_FAILED;
		}
		keep_alive();
	}
}

static void f021_report_fmstat(const char *op, target_addr_t addr, uint32_t fmstat)
{
	LOG_ERROR("F021 %s failed at " TARGET_ADDR_FMT ", FMSTAT 0x%08" PRIx32 "%s%s%s%s%s%s%s",
		op, addr, fmstat,
		(fmstat & FMSTAT_ILA) ? " ILA(illegal address)" : "",
		(fmstat & FMSTAT_PGV) ? " PGV(program verify)" : "",
		(fmstat & FMSTAT_EV) ? " EV(erase verify)" : "",
		(fmstat & FMSTAT_INVDAT) ? " INVDAT(0->1 program)" : "",
		(fmstat & FMSTAT_CSTAT) ? " CSTAT(command failed)" : "",
		(fmstat & FMSTAT_VOLTSTAT) ? " VOLTSTAT(core voltage)" : "",
		(fmstat & FMSTAT_SLOCK) ? " SLOCK(sector locked)" : "");
}

/* Fletcher checksum over TI_OTP_CSUM_HALFWORDS halfwords, high half of each word first */
static uint32_t f021_otp_checksum(const uint32_t *words)
{
	uint32_t sum1 = 0xffff, sum2 = 0xffff;

	for (unsigned int i = 0; i < TI_OTP_CSUM_HALFWORDS; i++) {
		uint32_t w = words[i / 2];
		uint32_t h = (i & 1) ? (w & 0xffff) : (w >> 16);

		sum1 += h;
		sum1 = (sum1 & 0xffff) + (sum1 >> 16);
		sum2 += sum1;
		sum2 = (sum2 & 0xffff) + (sum2 >> 16);
	}
	return sum1 | (sum2 << 16);
}

static int f021_read_ti_otp(struct target *target, unsigned int fapi_bank,
		uint32_t otp[TI_OTP_WORDS])
{
	uint32_t addr = TI_OTP_BASE + fapi_bank * TI_OTP_BANK_STRIDE;

	int retval = target_read_buffer(target, addr, TI_OTP_WORDS * 4, (uint8_t *)otp);
	if (retval != ERROR_OK)
		return retval;
	for (unsigned int i = 0; i < TI_OTP_WORDS; i++)
		otp[i] = target_buffer_get_u32(target, (uint8_t *)&otp[i]);

	uint32_t csum = f021_otp_checksum(&otp[TI_OTP_TIMING / 4]);
	if (csum != otp[TI_OTP_CHECKSUM / 4]) {
		LOG_ERROR("F021 TI OTP checksum mismatch for bank %u (0x%08" PRIx32
			" computed, 0x%08" PRIx32 " stored)", fapi_bank, csum,
			otp[TI_OTP_CHECKSUM / 4]);
		return ERROR_FLASH_OPERATION_FAILED;
	}
	return ERROR_OK;
}

#define OTP(otp, off)		((otp)[(off) / 4])
static inline uint32_t otp_field(const uint32_t *otp, unsigned int off,
		unsigned int msb, unsigned int lsb)
{
	return (otp[off / 4] & GENMASK(msb, lsb)) >> lsb;
}

#define OTP_FIELD(otp, off, msb, lsb)	otp_field(otp, off, msb, lsb)

/* HCLK in MHz, from the clock source selection and PLL1 settings */
static int f021_get_hclk(struct flash_bank *bank, unsigned int *hclk_mhz)
{
	struct f021_bank *info = bank->driver_priv;
	struct target *target = bank->target;
	uint32_t ghvsrc, pllctl1, pllctl2;

	if (info->hclk_mhz) {
		*hclk_mhz = info->hclk_mhz;
		return ERROR_OK;
	}

	int retval = target_read_u32(target, SYS_GHVSRC, &ghvsrc);
	if (retval != ERROR_OK)
		return retval;

	switch (ghvsrc & 0xf) {
	case 0:		/* OSCIN */
		*hclk_mhz = info->oscin_mhz;
		return ERROR_OK;
	case 1:		/* PLL1 */
		retval = target_read_u32(target, SYS_PLLCTL1, &pllctl1);
		if (retval == ERROR_OK)
			retval = target_read_u32(target, SYS_PLLCTL2, &pllctl2);
		if (retval != ERROR_OK)
			return retval;
		{
			uint64_t nf256 = (pllctl1 & 0xffff) + 256;	/* NF * 256 */
			uint64_t nr = ((pllctl1 >> 16) & 0x3f) + 1;
			uint64_t r = ((pllctl1 >> 24) & 0x1f) + 1;
			uint64_t od = ((pllctl2 >> 9) & 0x7) + 1;
			uint64_t khz = (uint64_t)info->oscin_mhz * 1000 * nf256 / (256 * nr * od * r);

			*hclk_mhz = (khz + 500) / 1000;
		}
		return ERROR_OK;
	default:
		LOG_ERROR("F021: cannot derive HCLK from clock source %" PRIu32
			"; pass hclk_mhz to the flash bank command", ghvsrc & 0xf);
		return ERROR_FAIL;
	}
}

static int f021_probe(struct flash_bank *bank)
{
	struct f021_bank *info = bank->driver_priv;
	struct target *target = bank->target;
	uint32_t devid, fcfg, otp_sectors;

	info->probed = false;

	if (target->endianness != TARGET_LITTLE_ENDIAN) {
		LOG_ERROR("F021: big-endian targets are not supported yet");
		return ERROR_FAIL;
	}

	int retval = target_read_u32(target, SYS_DEVID, &devid);
	if (retval != ERROR_OK)
		return retval;
	info->devid = devid;

	if ((devid & ~DEVID_REV_MASK) == F021_DEVID_L2FMC) {
		LOG_ERROR("F021: devices with the L2FMC flash controller are not supported");
		return ERROR_FAIL;
	}

	info->family = NULL;
	for (unsigned int i = 0; i < ARRAY_SIZE(f021_families); i++) {
		if ((devid & ~DEVID_REV_MASK) == f021_families[i].devid)
			info->family = &f021_families[i];
	}
	if (!info->family) {
		LOG_ERROR("F021: unknown device id 0x%08" PRIx32, devid);
		return ERROR_FAIL;
	}

	retval = target_read_u32(target, TI_OTP_BASE + info->fapi_bank * TI_OTP_BANK_STRIDE
			+ TI_OTP_SECTORS, &otp_sectors);
	if (retval != ERROR_OK)
		return retval;
	unsigned int num_sectors = otp_sectors >> 16;
	if (num_sectors == 0 || num_sectors == 0xffff || num_sectors > 32) {
		LOG_ERROR("F021: bank %u is not present", info->fapi_bank);
		return ERROR_FAIL;
	}

	/*
	 * FCFG_BANK[12:10] is the main bank width in 64 bit units,
	 * FCFG_BANK[27:26] the EEPROM bank width.
	 */
	retval = f021_read(target, FMC_FCFG_BANK, &fcfg);
	if (retval != ERROR_OK)
		return retval;
	if (info->fapi_bank == F021_EEPROM_BANK)
		info->row_width = ((fcfg >> 26) & 0x3) * 8;
	else
		info->row_width = ((fcfg >> 10) & 0x7) * 8;
	if (info->row_width != 8 && info->row_width != 16) {
		LOG_ERROR("F021: unexpected bank width in FCFG_BANK 0x%08" PRIx32, fcfg);
		return ERROR_FAIL;
	}
	bank->write_start_alignment = info->row_width;
	bank->write_end_alignment = info->row_width;

	free(bank->sectors);
	bank->sectors = NULL;

	if (info->fapi_bank == F021_EEPROM_BANK) {
		uint32_t sector_size = info->family->eeprom_sector_size;
		if (bank->size)
			num_sectors = MIN(num_sectors, bank->size / sector_size);
		bank->size = num_sectors * sector_size;
		bank->num_sectors = num_sectors;
		bank->sectors = alloc_block_array(0, sector_size, num_sectors);
		if (!bank->sectors)
			return ERROR_FAIL;
	} else {
		const uint32_t *sizes = info->family->bank0_sectors;
		unsigned int n_sizes = info->family->bank0_sectors_count;
		uint32_t limit = bank->size ? bank->size : UINT32_MAX;
		uint32_t offset = 0;
		unsigned int n = 0;

		bank->sectors = calloc(num_sectors, sizeof(struct flash_sector));
		if (!bank->sectors)
			return ERROR_FAIL;
		while (n < num_sectors) {
			/* every bank but bank 0 uses only 128 KiB sectors */
			uint32_t size = info->fapi_bank == 0 ? sizes[MIN(n, n_sizes - 1)] : 128 * 1024;
			if (offset + size > limit)
				break;
			bank->sectors[n].offset = offset;
			bank->sectors[n].size = size;
			bank->sectors[n].is_erased = -1;
			bank->sectors[n].is_protected = 0;
			offset += size;
			n++;
		}
		if (bank->size && offset != bank->size)
			LOG_WARNING("F021: bank size 0x%08" PRIx32 " does not end on a sector boundary,"
				" using 0x%08" PRIx32, bank->size, offset);
		bank->num_sectors = n;
		bank->size = offset;
	}

	info->probed = true;
	return ERROR_OK;
}

static int f021_auto_probe(struct flash_bank *bank)
{
	struct f021_bank *info = bank->driver_priv;

	if (info->probed)
		return ERROR_OK;
	return f021_probe(bank);
}

/*
 * Configure the flash state machine for program/erase of this bank:
 * the equivalent of Fapi_initializeFlashBanks(), Fapi_setActiveFlashBank()
 * and Fapi_enableMainBankSectors()/Fapi_enableEepromBankSectors().
 */
static int f021_setup(struct flash_bank *bank)
{
	struct f021_bank *info = bank->driver_priv;
	struct target *target = bank->target;
	uint32_t otp0[TI_OTP_WORDS], otp[TI_OTP_WORDS];
	uint32_t frdcntl, eeprom_cfg, fmac, nsec;
	unsigned int hclk;
	int retval;

	if (target->state != TARGET_HALTED) {
		LOG_ERROR("Target not halted");
		return ERROR_TARGET_NOT_HALTED;
	}

	retval = f021_get_hclk(bank, &hclk);
	if (retval != ERROR_OK)
		return retval;
	if (hclk < 10) {
		LOG_ERROR("F021: HCLK must be at least 10 MHz for program/erase (is %u MHz)", hclk);
		return ERROR_FLASH_OPERATION_FAILED;
	}

	retval = f021_read(target, FMC_FRDCNTL, &frdcntl);
	if (retval == ERROR_OK)
		retval = f021_read(target, FMC_EEPROM_CONFIG, &eeprom_cfg);
	if (retval != ERROR_OK)
		return retval;
	unsigned int rwait = ((frdcntl >> 8) & 0xf) + 1;
	unsigned int ewait = ((eeprom_cfg >> 16) & 0xf) + 1;

	/* the TI library selects bank 7 before reading the bank 0 OTP block */
	retval = f021_set_field(target, FMC_FMAC, 2, 0, 7);
	if (retval != ERROR_OK)
		return retval;

	retval = f021_read_ti_otp(target, 0, otp0);
	if (retval != ERROR_OK)
		return retval;
	if (info->fapi_bank == 0) {
		memcpy(otp, otp0, sizeof(otp));
	} else {
		retval = f021_read_ti_otp(target, info->fapi_bank, otp);
		if (retval != ERROR_OK)
			return retval;
	}

	/*
	 * Flash clock in units of 1/16 MHz. The OTP time values are in
	 * quarter microseconds, hence the >> 6 below (16 * 4).
	 */
	unsigned int wait = info->fapi_bank == F021_EEPROM_BANK ? ewait : rwait;
	uint32_t fclk16 = hclk * 16 / wait;
	unsigned int sm_freq = OTP_FIELD(otp, 0x2c, 11, 0);
	if (sm_freq < hclk / (2 * wait)) {
		LOG_ERROR("F021: flash clock too high for bank %u: HCLK %u MHz with %s=%u;"
			" increase the wait states", info->fapi_bank, hclk,
			info->fapi_bank == F021_EEPROM_BANK ? "EWAIT" : "RWAIT", wait - 1);
		return ERROR_FLASH_OPERATION_FAILED;
	}
	LOG_DEBUG("F021: HCLK %u MHz, %s %u, bank %u", hclk,
		info->fapi_bank == F021_EEPROM_BANK ? "EWAIT" : "RWAIT", wait - 1, info->fapi_bank);

	/* --- Fapi_initializeFlashBanks(): global settings, from the bank 0 OTP --- */
	struct {
		uint32_t off;
		unsigned int msb, lsb;
		uint32_t val;
	} init[] = {
		/* read margin control off: RMBSEM, RM1, RM0 */
		{ FMC_FSPRD, 15, 8, 0 },
		{ FMC_FSPRD, 1, 0, 0 },
		{ FMC_FSM_WR_ENA, 2, 0, FSM_WR_ENA_ENABLE },
		/* PGM_OSU = PSU, ERA_OSU = ESU */
		{ FMC_FSM_PE_OSU, 15, 8, OTP_FIELD(otp0, 0x20, 31, 24) },
		{ FMC_FSM_PE_OSU, 7, 0, OTP_FIELD(otp0, 0x20, 23, 16) },
		/* PGM_VSU = PVSU, ERA_VSU = EVSU */
		{ FMC_FSM_PE_VSU, 15, 8, OTP_FIELD(otp0, 0x20, 15, 8) },
		{ FMC_FSM_PE_VSU, 7, 0, OTP_FIELD(otp0, 0x20, 7, 0) },
		/* CMP_VSU = CVSU, ADD_EXZ = Add_EXEZSU */
		{ FMC_FSM_CMP_VSU, 11, 0, OTP_FIELD(otp0, 0x24, 11, 0) },
		{ FMC_FSM_CMP_VSU, 15, 12, OTP_FIELD(otp0, 0x24, 15, 12) },
		/* VSTAT_CNT = VSTAT */
		{ FMC_FSM_VSTAT, 15, 12, OTP_FIELD(otp0, 0x2c, 15, 12) },
		/* REP_VSU = RVSU */
		{ FMC_FSM_EX_VAL, 15, 8, OTP_FIELD(otp0, 0x24, 31, 24) },
		/* RD_H = RH */
		{ FMC_FSM_RD_H, 7, 0, OTP_FIELD(otp0, 0x28, 23, 16) },
		/* MAX_PRG_PUL = MAX_PP */
		{ FMC_FSM_PRG_PUL, 11, 0, OTP_FIELD(otp0, 0x34, 15, 0) },
		/* MAX_EC_LEVEL = VHV_E */
		{ FMC_FSM_ERA_PUL, 24, 16, OTP_FIELD(otp0, 0x40, 15, 0) },
		/* EC_STEP_SIZE = 0 */
		{ FMC_FSM_STEP_SIZE, 24, 16, 0 },
		/* EC_STEP_HEIGHT = VHV_EStep - 1 */
		{ FMC_FSM_EC_STEP_HEIGHT, 6, 0, OTP(otp0, 0x30) - 1 },
		/* ONE_TIME_GOOD | DBG_SHORT_ROW = 0xa */
		{ FMC_FSM_ST_MACHINE, 31, 0, 0x4500 },
		{ FMC_FLOCK, 15, 0, 0xaa55 },
		{ FMC_FVREADCT, 3, 0, OTP_FIELD(otp0, 0x48, 15, 8) },
		{ FMC_FVHVCT3, 31, 0, 0 },
		{ FMC_FBSTROBES, 31, 0, 0x10104 },
		{ FMC_FPSTROBES, 31, 0, 0x103 },
		{ FMC_FBMODE, 31, 0, 0 },
		{ FMC_FTCR, 6, 0, 0 },
		/* VCG2P5CT = VCG, VIN_CT = VINH */
		{ FMC_FVNVCT, 12, 8, OTP_FIELD(otp0, 0x44, 15, 8) },
		{ FMC_FVNVCT, 4, 0, OTP_FIELD(otp0, 0x44, 7, 0) },
		{ FMC_FVSLP, 15, 12, OTP_FIELD(otp0, 0x48, 31, 24) },
		{ FMC_FVWLCT, 4, 0, OTP_FIELD(otp0, 0x48, 23, 16) },
		{ FMC_FSEQPMP, 7, 0, OTP_FIELD(otp0, 0x2c, 23, 16) },
		{ FMC_FPSTROBES, 31, 0, 0x103 },
		{ FMC_FBSTROBES, 31, 0, 0x10104 },
		{ FMC_FLOCK, 15, 0, 0 },
		{ FMC_FSM_WR_ENA, 2, 0, FSM_WR_ENA_DISABLE },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(init); i++) {
		retval = f021_set_field(target, init[i].off, init[i].msb, init[i].lsb, init[i].val);
		if (retval != ERROR_OK)
			return retval;
	}

	/* --- Fapi_setActiveFlashBank(): bank select and clock-scaled timing --- */
	retval = f021_set_field(target, FMC_FMAC, 2, 0, info->fapi_bank);
	if (retval == ERROR_OK)
		retval = f021_read(target, FMC_FMAC, &fmac);
	if (retval != ERROR_OK)
		return retval;
	if ((fmac & 7) != info->fapi_bank) {
		LOG_ERROR("F021: bank %u cannot be selected", info->fapi_bank);
		return ERROR_FLASH_OPERATION_FAILED;
	}

#define SCALE(v)	(((v) * fclk16) >> 6)
	struct {
		uint32_t off;
		unsigned int msb, lsb;
		uint32_t val;
	} active[] = {
		{ FMC_FSM_WR_ENA, 2, 0, FSM_WR_ENA_ENABLE },
		/* PROG_PUL_WIDTH = PROG_PW */
		{ FMC_FSM_PRG_PW, 15, 0, SCALE(OTP_FIELD(otp, 0x38, 15, 0)) },
		/* erase pulse width = ERA_PW */
		{ FMC_FSM_ERA_PW, 31, 0, SCALE(OTP(otp, 0x3c)) },
		/* EXE_VALD = PVAcc */
		{ FMC_FSM_EX_VAL, 7, 0, SCALE(OTP_FIELD(otp, 0x24, 23, 16)) },
		/* PGM_OH = PH */
		{ FMC_FSM_P_OH, 15, 8, SCALE(OTP_FIELD(otp, 0x28, 31, 24)) },
		/* ERA_OH = EH */
		{ FMC_FSM_ERA_OH, 15, 0, SCALE(OTP_FIELD(otp, 0x2c, 31, 24)) },
		/* PGM_VH = PVH */
		{ FMC_FSM_PE_VH, 15, 8, SCALE(OTP_FIELD(otp, 0x28, 15, 8)) },
		/* BEG_EC_LEVEL = VHV_EStart */
		{ FMC_FSM_PRG_PUL, 24, 16, OTP_FIELD(otp, 0x30, 24, 16) },
		/* MAX_ERA_PUL = MAX_EP */
		{ FMC_FSM_ERA_PUL, 11, 0, OTP_FIELD(otp, 0x38, 27, 16) },
		{ FMC_FLOCK, 15, 0, 0xaa55 },
		/* VHVCT_E = VHV_E, VHVCT_PV = VHV_PV, VHVCT_P = VHV_P */
		{ FMC_FVHVCT1, 24, 16, OTP_FIELD(otp, 0x40, 8, 0) },
		{ FMC_FVHVCT1, 8, 0, OTP_FIELD(otp, 0x44, 24, 16) },
		{ FMC_FVHVCT2, 24, 16, OTP_FIELD(otp, 0x40, 24, 16) },
		{ FMC_FLOCK, 15, 0, 0 },
		{ FMC_FSM_WR_ENA, 2, 0, FSM_WR_ENA_DISABLE },
	};
#undef SCALE

	for (unsigned int i = 0; i < ARRAY_SIZE(active); i++) {
		retval = f021_set_field(target, active[i].off, active[i].msb, active[i].lsb,
				active[i].val);
		if (retval != ERROR_OK)
			return retval;
	}

	/* --- sector enable: all sectors of the bank --- */
	nsec = OTP_FIELD(otp, TI_OTP_SECTORS, 31, 16);
	uint32_t mask = (nsec >= 32) ? 0xffffffff : (BIT(nsec) - 1);

	retval = f021_set_field(target, FMC_FBPROT, 0, 0, 1);
	if (retval == ERROR_OK)
		retval = f021_write_reg(target, FMC_FSM_WR_ENA, FSM_WR_ENA_ENABLE);
	if (retval != ERROR_OK)
		return retval;

	if (info->fapi_bank == F021_EEPROM_BANK) {
		retval = f021_write_reg(target, FMC_FBSE, mask & 0xffff);
		if (retval == ERROR_OK)
			retval = f021_write_reg(target, FMC_FSM_SECTOR, 0xffff0000 ^ (mask << 16));
		if (retval == ERROR_OK)
			retval = f021_write_reg(target, FMC_FSM_SECTOR1, ~mask);
		if (retval == ERROR_OK)
			retval = f021_write_reg(target, FMC_FSM_SECTOR2, 0xffffffff);
	} else {
		mask &= 0xffff;
		retval = f021_write_reg(target, FMC_FBSE, mask);
		if (retval == ERROR_OK)
			retval = f021_write_reg(target, FMC_FSM_SECTOR1, 0xffff0000 ^ (mask << 16));
	}

	if (retval == ERROR_OK)
		retval = f021_write_reg(target, FMC_FSM_WR_ENA, FSM_WR_ENA_DISABLE);
	if (retval == ERROR_OK)
		retval = f021_set_field(target, FMC_FBPROT, 0, 0, 0);
	return retval;
}

static int f021_erase(struct flash_bank *bank, unsigned int first, unsigned int last)
{
	struct target *target = bank->target;
	uint32_t fmstat;

	int retval = f021_setup(bank);
	if (retval != ERROR_OK)
		return retval;

	for (unsigned int i = first; i <= last; i++) {
		target_addr_t addr = bank->base + bank->sectors[i].offset;

		retval = f021_wait_idle(target, F021_ERASE_TIMEOUT_MS, &fmstat);
		if (retval == ERROR_OK)
			retval = f021_fsm_cmd(target, FSM_CMD_CLEAR_STATUS);
		if (retval == ERROR_OK)
			retval = f021_write_reg(target, FMC_FADDR, (uint32_t)addr);
		if (retval == ERROR_OK)
			retval = f021_fsm_cmd(target, FSM_CMD_ERASE_SECTOR);
		if (retval == ERROR_OK)
			retval = f021_wait_idle(target, F021_ERASE_TIMEOUT_MS, &fmstat);
		if (retval != ERROR_OK)
			return retval;
		if (fmstat & FMSTAT_ERR) {
			f021_report_fmstat("erase", addr, fmstat);
			return ERROR_FLASH_OPERATION_FAILED;
		}
		bank->sectors[i].is_erased = 1;
	}
	return ERROR_OK;
}

/* slow path, one row at a time through debugger memory accesses */
/*
 * ECC of the 64-bit word at addr, from the FMC's FEMU ECC calculator (what
 * Fapi_calculateEcc does). lo is the word at the lower address. The FSM
 * does not generate ECC by itself: each program operation takes the ECC
 * from FWPWRITE_ECC, byte (n ^ 3) for the n-th 64-bit word of the row.
 */
static int f021_calc_ecc(struct target *target, uint32_t addr, uint32_t lo,
		uint32_t hi, uint8_t *ecc)
{
	uint32_t val;
	int retval = f021_write_reg(target, FMC_FEMU_ADDR, addr);
	if (retval == ERROR_OK)
		retval = f021_write_reg(target, FMC_FEMU_DMSW, lo);
	if (retval == ERROR_OK)
		retval = f021_write_reg(target, FMC_FEMU_DLSW, hi);
	if (retval == ERROR_OK)
		retval = f021_read(target, FMC_FEMU_ECC, &val);
	if (retval == ERROR_OK)
		*ecc = val & 0xff;
	return retval;
}

static int f021_write_host(struct flash_bank *bank, const uint8_t *buffer,
		uint32_t offset, uint32_t count)
{
	struct f021_bank *info = bank->driver_priv;
	struct target *target = bank->target;
	uint32_t fmstat;
	int retval = ERROR_OK;

	for (uint32_t pos = 0; pos < count; pos += info->row_width) {
		const uint8_t *row = buffer + pos;
		target_addr_t addr = bank->base + offset + pos;
		bool blank = true;

		for (unsigned int i = 0; i < info->row_width; i++)
			blank &= row[i] == 0xff;
		if (blank)
			continue;

		retval = f021_wait_idle(target, F021_PROGRAM_TIMEOUT_MS, &fmstat);
		if (retval == ERROR_OK)
			retval = f021_fsm_cmd(target, FSM_CMD_CLEAR_STATUS);
		if (retval == ERROR_OK)
			retval = f021_write_reg(target, FMC_FADDR, (uint32_t)addr);
		for (unsigned int i = 0; retval == ERROR_OK && i < info->row_width; i += 4)
			retval = f021_write_reg(target, FMC_FWPWRITE0 + i,
					target_buffer_get_u32(target, row + i));
		for (unsigned int i = 0; retval == ERROR_OK && i < info->row_width; i += 8) {
			uint8_t ecc;

			retval = f021_calc_ecc(target, (uint32_t)addr + i,
					target_buffer_get_u32(target, row + i),
					target_buffer_get_u32(target, row + i + 4), &ecc);
			if (retval == ERROR_OK)
				retval = target_write_u8(target,
						FMC_BASE + FMC_FWPWRITE_ECC + ((i / 8) ^ 3), ecc);
		}
		if (retval == ERROR_OK)
			retval = f021_fsm_cmd(target, FSM_CMD_PROGRAM);
		if (retval == ERROR_OK)
			retval = f021_wait_idle(target, F021_PROGRAM_TIMEOUT_MS, &fmstat);
		if (retval != ERROR_OK)
			return retval;
		if (fmstat & FMSTAT_ERR) {
			f021_report_fmstat("program", addr, fmstat);
			return ERROR_FLASH_OPERATION_FAILED;
		}
	}
	return retval;
}

static int f021_write_algo(struct flash_bank *bank, const uint8_t *buffer,
		uint32_t offset, uint32_t count)
{
	struct f021_bank *info = bank->driver_priv;
	struct target *target = bank->target;
	struct working_area *algo, *source;
	struct reg_param reg_params[5];
	struct arm_algorithm arm_algo;
	uint32_t buffer_size = 16 * 1024;
	int retval;

	if (target_alloc_working_area_try(target, sizeof(f021_write_code), &algo) != ERROR_OK)
		return ERROR_TARGET_RESOURCE_NOT_AVAILABLE;

	retval = target_write_buffer(target, algo->address, sizeof(f021_write_code),
			f021_write_code);
	if (retval != ERROR_OK) {
		target_free_working_area(target, algo);
		return retval;
	}

	while (target_alloc_working_area_try(target, buffer_size, &source) != ERROR_OK) {
		buffer_size /= 2;
		if (buffer_size < 256) {
			target_free_working_area(target, algo);
			return ERROR_TARGET_RESOURCE_NOT_AVAILABLE;
		}
	}

	arm_algo.common_magic = ARM_COMMON_MAGIC;
	arm_algo.core_mode = ARM_MODE_SVC;
	arm_algo.core_state = ARM_STATE_ARM;

	init_reg_param(&reg_params[0], "r0", 32, PARAM_IN_OUT);
	init_reg_param(&reg_params[1], "r1", 32, PARAM_OUT);
	init_reg_param(&reg_params[2], "r2", 32, PARAM_OUT);
	init_reg_param(&reg_params[3], "r3", 32, PARAM_OUT);
	init_reg_param(&reg_params[4], "r4", 32, PARAM_IN);

	target_addr_t addr = bank->base + offset;
	while (count > 0) {
		uint32_t chunk = MIN(count, buffer_size);

		retval = target_write_buffer(target, source->address, chunk, buffer);
		if (retval != ERROR_OK)
			break;

		buf_set_u32(reg_params[0].value, 0, 32, addr);
		buf_set_u32(reg_params[1].value, 0, 32, source->address);
		buf_set_u32(reg_params[2].value, 0, 32, chunk);
		buf_set_u32(reg_params[3].value, 0, 32, info->row_width);

		/* worst case program time is well below 1 ms per row */
		unsigned int timeout = 1000 + chunk / info->row_width;
		retval = target_run_algorithm(target, 0, NULL, ARRAY_SIZE(reg_params), reg_params,
				algo->address, algo->address + F021_WRITE_EXIT_OFFSET,
				timeout, &arm_algo);
		if (retval != ERROR_OK) {
			LOG_ERROR("F021: failed to run the write algorithm");
			break;
		}

		uint32_t fmstat = buf_get_u32(reg_params[4].value, 0, 32);
		if (fmstat) {
			f021_report_fmstat("program", buf_get_u32(reg_params[0].value, 0, 32), fmstat);
			retval = ERROR_FLASH_OPERATION_FAILED;
			break;
		}

		buffer += chunk;
		addr += chunk;
		count -= chunk;
	}

	for (unsigned int i = 0; i < ARRAY_SIZE(reg_params); i++)
		destroy_reg_param(&reg_params[i]);
	target_free_working_area(target, source);
	target_free_working_area(target, algo);
	return retval;
}

static int f021_write(struct flash_bank *bank, const uint8_t *buffer,
		uint32_t offset, uint32_t count)
{
	struct f021_bank *info = bank->driver_priv;
	int retval;

	/* the flash core pads writes to write_{start,end}_alignment */
	if (offset % info->row_width || count % info->row_width) {
		LOG_ERROR("F021: writes must be aligned to %u bytes", info->row_width);
		return ERROR_FLASH_DST_BREAKS_ALIGNMENT;
	}

	retval = f021_setup(bank);
	if (retval != ERROR_OK)
		return retval;

	retval = f021_write_algo(bank, buffer, offset, count);
	if (retval == ERROR_TARGET_RESOURCE_NOT_AVAILABLE) {
		LOG_WARNING("F021: no working area available, falling back to slow writes");
		retval = f021_write_host(bank, buffer, offset, count);
	}
	return retval;
}

static int f021_protect_check(struct flash_bank *bank)
{
	/* the driver enables all sectors before program/erase */
	for (unsigned int i = 0; i < bank->num_sectors; i++)
		bank->sectors[i].is_protected = 0;
	return ERROR_OK;
}

static int f021_info(struct flash_bank *bank, struct command_invocation *cmd)
{
	struct f021_bank *info = bank->driver_priv;
	unsigned int hclk;

	if (!info->probed) {
		command_print_sameline(cmd, "F021 flash (not probed)");
		return ERROR_OK;
	}

	command_print_sameline(cmd, "TI F021 flash, %s (DEVID 0x%08" PRIx32 "), bank %u,"
		" %u byte rows", info->family->name, info->devid, info->fapi_bank, info->row_width);
	if (f021_get_hclk(bank, &hclk) == ERROR_OK)
		command_print_sameline(cmd, ", HCLK %u MHz", hclk);
	return ERROR_OK;
}

const struct flash_driver f021_flash = {
	.name = "f021",
	.usage = "<base> <size> 0 0 <target> [oscin_mhz [hclk_mhz]]",
	.flash_bank_command = f021_flash_bank_command,
	.erase = f021_erase,
	.write = f021_write,
	.read = default_flash_read,
	.probe = f021_probe,
	.auto_probe = f021_auto_probe,
	.erase_check = default_flash_blank_check,
	.protect_check = f021_protect_check,
	.info = f021_info,
	.free_driver_priv = default_flash_free_driver_priv,
};
