# TI Hercules F021 flash: programming without the F021 Flash API

TI supports programming the F021 flash of the Hercules RM4x and TMS570LSxx
devices only through the "F021 Flash API", a closed source library. Code
Composer Studio's flash plugin (`libFlashHercules.so`) loads it into the target
RAM as a set of small programs (`*.alg`: `progw`, `erasew`, `blankw`, ...,
linked against `f021_R4_le.nfl` / `f021_R4_be.nfl`, API version 2.06).

The register-level sequence below was reconstructed from those target-side
images, which are TI COFF files that still carry DWARF debug information
(register structure layouts, bitfield names, the TI OTP layout and the API
enums). The TRM documents only part of the flash controller, the
flash state machine (FSM) timing and voltage registers are not documented.

The OpenOCD driver (`src/flash/nor/f021.c`) does the setup from the host and
uses the loop in `f021_write.S` (written from scratch, no TI code) to feed the
FSM. Nothing from TI is distributed.

This covers devices with the FMC flash controller (RM41/42/44/46/48,
TMS570LS02/03/04/07/09/11/12/21/31). RM57 and TMS570LC43 use the L2FMC, which
is similar but not covered here.

## Address map

| Address                         | Contents                                   |
|---------------------------------|--------------------------------------------|
| `0x00000000`                    | bank 0 (program flash)                     |
| `0x00180000` (RM48, LS31)       | bank 1                                     |
| `0xF0200000`                    | bank 7 (EEPROM emulation / data flash)     |
| `0xF0400000`                    | bank 0/1 ECC, one byte per 64 data bits    |
| `0xF0100000`                    | bank 7 ECC                                 |
| `0xF0000000`                    | bank 0 customer OTP (`0xF000E000` bank 7)  |
| `0xF0080000 + bank * 0x2000`    | TI OTP of the bank                         |
| `0xFFF87000`                    | flash memory controller (FMC) registers    |

## TI OTP block

At `0xF0080150 + bank * 0x2000`. Holds the factory programming parameters.
Little-endian word view (offsets relative to the block):

| Off  | Bits  | Name                 | Used for                              |
|------|-------|----------------------|---------------------------------------|
| 0x00 | 15:0  | ChecksumLength       |                                       |
| 0x00 | 31:16 | OtpVersion           |                                       |
| 0x04 |       | OtpChecksum          |                                       |
| 0x08 | 15:0  | NumberOfBanks        |                                       |
| 0x08 | 31:16 | NumberOfSectors      | sector enable mask                    |
| 0x0C | 15:0  | MemorySize           |                                       |
| 0x0C | 31:16 | Package              |                                       |
| 0x10 | 7:0   | SiliconRevision      |                                       |
| 0x10 | 31:8  | AsicNumber           |                                       |
| 0x14 |       | LotNumber            |                                       |
| 0x18 | 15:0  | WaferNumber          |                                       |
| 0x18 | 31:16 | Flowbits             |                                       |
| 0x1C | 15:0  | YCoordinate          |                                       |
| 0x1C | 31:16 | XCoordinate          |                                       |
| 0x20 | 7:0   | EVSU                 | FSM_PE_VSU.ERA_VSU                    |
| 0x20 | 15:8  | PVSU                 | FSM_PE_VSU.PGM_VSU                    |
| 0x20 | 23:16 | ESU                  | FSM_PE_OSU.ERA_OSU                    |
| 0x20 | 31:24 | PSU                  | FSM_PE_OSU.PGM_OSU                    |
| 0x24 | 11:0  | CVSU                 | FSM_CMP_VSU.CMP_VSU                   |
| 0x24 | 15:12 | Add_EXEZSU           | FSM_CMP_VSU.ADD_EXZ                   |
| 0x24 | 23:16 | PVAcc                | FSM_EX_VAL.EXE_VALD (scaled)          |
| 0x24 | 31:24 | RVSU                 | FSM_EX_VAL.REP_VSU                    |
| 0x28 | 7:0   | PVH2                 | (unused)                              |
| 0x28 | 15:8  | PVH                  | FSM_PE_VH.PGM_VH (scaled)             |
| 0x28 | 23:16 | RH                   | FSM_RD_H.RD_H                         |
| 0x28 | 31:24 | PH                   | FSM_P_OH.PGM_OH (scaled)              |
| 0x2C | 11:0  | SmFrequency          | maximum FCLK / 2, MHz                 |
| 0x2C | 15:12 | VSTAT                | FSM_VSTAT.VSTAT_CNT                   |
| 0x2C | 23:16 | Sequence             | FSEQPMP.SEQ_PUMP                      |
| 0x2C | 31:24 | EH                   | FSM_ERA_OH.ERA_OH (scaled)            |
| 0x30 | 15:0  | VHV_EStep            | FSM_EC_STEP_HEIGHT = VHV_EStep - 1    |
| 0x30 | 31:16 | VHV_EStart           | FSM_PRG_PUL.BEG_EC_LEVEL              |
| 0x34 | 15:0  | MAX_PP               | FSM_PRG_PUL.MAX_PRG_PUL               |
| 0x38 | 15:0  | PROG_PW              | FSM_PRG_PW (scaled)                   |
| 0x38 | 31:16 | MAX_EP               | FSM_ERA_PUL.MAX_ERA_PUL               |
| 0x3C |       | ERA_PW               | FSM_ERA_PW (scaled)                   |
| 0x40 | 15:0  | VHV_E                | FVHVCT1.VHVCT_E, FSM_ERA_PUL.MAX_EC_LEVEL |
| 0x40 | 31:16 | VHV_P                | FVHVCT2.VHVCT_P                       |
| 0x44 | 7:0   | VINH                 | FVNVCT.VIN_CT                         |
| 0x44 | 15:8  | VCG                  | FVNVCT.VCG2P5CT                       |
| 0x44 | 31:16 | VHV_PV               | FVHVCT1.VHVCT_PV                      |
| 0x48 | 15:8  | VRead                | FVREADCT.VREADCT                      |
| 0x48 | 23:16 | VWL_P                | FVWLCT.VWLCT_P                        |
| 0x48 | 31:24 | (VSL_P)              | FVSLP.VSL_P                           |
| 0x4C |       | checksum of 0x20-0x4B|                                       |

The checksum is a Fletcher-32 variant over the 22 halfwords at 0x20..0x4B,
taking the high halfword of each word first. Both sums start at 0xFFFF and
are folded (`s = (s & 0xffff) + (s >> 16)`) after each addition; the result is
`sum1 | sum2 << 16`.

"Scaled" values are times in units of 0.25 us. They are converted to FCLK
cycles as `reg = value * fclk16 >> 6`, with `fclk16 = HCLK_MHz * 16 /
(wait + 1)`. `wait` is FRDCNTL.RWAIT for banks 0/1 and EEPROM_CONFIG.EWAIT
for bank 7. Programming requires HCLK >= 10 MHz and `SmFrequency >= HCLK /
(2 * (wait + 1))`.

Example values (RM42L432, bank 0): PROG_PW 16 (4 us), ERA_PW 4000 (1 ms),
MAX_PP 20, MAX_EP 2000, SmFrequency 25 (FCLK at most 50 MHz). Bank 7 has
SmFrequency 10.

## FMC registers

Base `0xFFF87000`. "Doc" marks registers the TRM describes; the rest were
named from the API's debug information. The voltage and FSM timing registers
(0x080-0x0A8 and 0x200-0x27C) are writable only while FLOCK = 0xAA55 and/or
FSM_WR_ENA = 5.

| Off   | Name            | Doc | Fields / notes                                        |
|-------|-----------------|-----|-------------------------------------------------------|
| 0x000 | FRDCNTL         | yes | RWAIT[11:8]                                           |
| 0x004 | FSPRD           |     | RM0[0], RM1[1] read margin, RMBSEM[15:8], DIS_PREEMPT[16] |
| 0x008 | FEDACCTRL1      | yes |                                                       |
| 0x030 | FBPROT          | yes | PROTL1DIS[0]: allows writing FBSE                     |
| 0x034 | FBSE            | yes | sector enable bitmask                                 |
| 0x038 | FBBUSY          |     |                                                       |
| 0x03C | FBAC            | yes |                                                       |
| 0x050 | FMAC            | yes | BANK[2:0]: bank addressed by the FSM                  |
| 0x054 | FMSTAT          | yes | see below                                             |
| 0x064 | FLOCK           |     | ENCOM[15:0]: 0xAA55 unlocks the voltage registers     |
| 0x080 | FVREADCT        |     | VREADCT[3:0]                                          |
| 0x084 | FVHVCT1         |     | VHVCT_PV[8:0], VHVCT_E[24:16]                         |
| 0x088 | FVHVCT2         |     | VHVCT_C[8:0], VHVCT_P[24:16]                          |
| 0x08C | FVHVCT3         |     | VHVCT_READ[8:0], WCT[19:16]                           |
| 0x090 | FVNVCT          |     | VIN_CT[4:0], VCG2P5CT[12:8]                           |
| 0x094 | FVSLP           |     | VSL_P[15:12]                                          |
| 0x098 | FVWLCT          |     | VWLCT_P[4:0]                                          |
| 0x058 | FEMU_DLSW       |     | ECC calculator: second (higher address) data word     |
| 0x05C | FEMU_DMSW       |     | ECC calculator: first (lower address) data word       |
| 0x060 | FEMU_ECC        |     | ECC calculator result [7:0]                           |
| 0x068 | FEMU_ADDR       |     | ECC calculator: address of the 64-bit word            |
| 0x0A8 | FSEQPMP         |     | SEQ_PUMP[7:0]                                         |
| 0x100 | FBSTROBES       |     | set to 0x00010104                                     |
| 0x104 | FPSTROBES       |     | set to 0x00000103                                     |
| 0x108 | FBMODE          |     | set to 0                                              |
| 0x10C | FTCR            |     | TCR[6:0], cleared                                     |
| 0x110 | FADDR           |     | FSM command address                                   |
| 0x11C | FTCTRL          |     | not used by the library; bit 24 does not stick        |
| 0x120 | FWPWRITE0..7    |     | write data buffer, 0x120..0x13C                       |
| 0x140 | FWPWRITE_ECC    |     | ECC bytes; byte `3 - ((addr >> 3) & 3)` belongs to the 64 bits at addr |
| 0x200 | FSM_GLBCTRL     |     | CLKSEL[0]                                             |
| 0x204 | FSM_STATE       |     | OTP_ACT[6], TIOTP_ACT[7], FSM_ACT[8], EXECUTEZ[10], CTRLENZ[11] |
| 0x208 | FSM_STATUS      |     | INV_DAT[0], OVR_PUL_CNT[1], NON_OP[2]                 |
| 0x20C | FSM_COMMAND     |     | command[5:0]                                          |
| 0x210 | FSM_PE_OSU      |     | ERA_OSU[7:0], PGM_OSU[15:8]                           |
| 0x214 | FSM_VSTAT       |     | VSTAT_CNT[15:12]                                      |
| 0x218 | FSM_PE_VSU      |     | ERA_VSU[7:0], PGM_VSU[15:8]                           |
| 0x21C | FSM_CMP_VSU     |     | CMP_VSU[11:0], ADD_EXZ[15:12]                         |
| 0x220 | FSM_EX_VAL      |     | EXE_VALD[7:0], REP_VSU[15:8]                          |
| 0x224 | FSM_RD_H        |     | RD_H[7:0]                                             |
| 0x228 | FSM_P_OH        |     | PGM_OH[15:8]                                          |
| 0x22C | FSM_ERA_OH      |     | ERA_OH[15:0]                                          |
| 0x230 | FSM_SAV_PUL     |     | SAV_P_PUL[11:0]                                       |
| 0x234 | FSM_PE_VH       |     | ERA_VH[7:0], PGM_VH[15:8]                             |
| 0x240 | FSM_PRG_PW      |     | PROG_PUL_WIDTH[15:0], FCLK cycles                     |
| 0x244 | FSM_ERA_PW      |     | erase pulse width, FCLK cycles                        |
| 0x254 | FSM_SAV_ERA_PUL |     | SAV_ERA_PUL[11:0]                                     |
| 0x258 | FSM_TIMER       |     |                                                       |
| 0x268 | FSM_PRG_PUL     |     | MAX_PRG_PUL[11:0], BEG_EC_LEVEL[24:16]                |
| 0x26C | FSM_ERA_PUL     |     | MAX_ERA_PUL[11:0], MAX_EC_LEVEL[24:16]                |
| 0x270 | FSM_STEP_SIZE   |     | EC_STEP_SIZE[24:16]                                   |
| 0x274 | FSM_PUL_CNTR    |     | PUL_CNTR[11:0], CUR_EC_LEVEL[24:16]                   |
| 0x278 | FSM_EC_STEP_HEIGHT |  | EC_STEP_HEIGHT[6:0]                                   |
| 0x27C | FSM_ST_MACHINE  |     | OVERRIDE[0], INV_DATA[1], CMD_EN[2], DIS_TST_EN[3], PREC_STOP_EN[4], PGM_SEC_COF_EN[5], DBG_SHORT_ROW[10:7], DO_REDU_COL[11], ONE_TIME_GOOD[14], RV_INT_EN[16], RV_RES[17], RV_SEC_EN[18], RANDOM[19], CMPV_ALLOWED[20], ALL_BANKS[21], FSM_EVT_EN[22], DO_PRECOND[23]; set to 0x4500 |
| 0x288 | FSM_WR_ENA      | yes | WR_ENA[2:0]: 5 = enable, 2 = disable                  |
| 0x28C | FSM_ACC_PP      |     | accumulated program pulses                            |
| 0x290 | FSM_ACC_EP      |     | accumulated erase pulses                              |
| 0x2A4 | FSM_SECTOR      | yes | bank 7: sector enables, inverted, in [31:16]          |
| 0x2B4 | FSM_EXECUTE     |     | write byte 0x15 to start the command in FSM_COMMAND   |
| 0x2B8 | EEPROM_CONFIG   | yes | EWAIT[19:16]                                          |
| 0x2C0 | FSM_SECTOR1     |     | bank 0/1: ~enable mask in [31:16]; bank 7: ~mask      |
| 0x2C4 | FSM_SECTOR2     |     | bank 7 sectors 32..63, inverted                       |
| 0x400 | FCFG_BANK       | yes | main bank width [12:10] and EEPROM bank width [27:26] in 64 bit units; ECC width [9:7] / [24:23] bytes |

FMSTAT (documented): SLOCK[0], PSUSP[1], ESUSP[2], VOLTSTAT[3], CSTAT[4],
INVDAT[5], PGM[6], ERS[7], BUSY[8], EV[10], PGV[12], ILA[14].

## FSM commands

| Value | Command        |
|-------|----------------|
| 0x02  | ProgramData    |
| 0x06  | EraseSector    |
| 0x08  | EraseBank      |
| 0x0E  | ValidateSector |
| 0x10  | ClearStatus    |
| 0x14  | ProgramResume  |
| 0x16  | EraseResume    |
| 0x18  | ClearMore      |

To issue one: `FSM_WR_ENA = 5; FSM_COMMAND = cmd; FSM_EXECUTE (byte) = 0x15;
FSM_WR_ENA = 2`, then wait for FMSTAT.BUSY to clear.

## Sequences

### Fapi_initializeFlashBanks(HCLK MHz)

1. Fail if HCLK < 10.
2. FMAC.BANK = 7, read the bank 0 TI OTP block and check its checksum.
3. Check SmFrequency for bank 0 (RWAIT) and bank 7 (EWAIT, bank 7 OTP).
4. FSPRD: clear RMBSEM, RM1 and RM0.
5. FSM_WR_ENA = 5, then, from the bank 0 OTP: FSM_PE_OSU, FSM_PE_VSU,
   FSM_CMP_VSU, FSM_VSTAT, FSM_EX_VAL.REP_VSU, FSM_RD_H, FSM_PRG_PUL.MAX_PRG_PUL,
   FSM_ERA_PUL.MAX_EC_LEVEL, FSM_STEP_SIZE = 0, FSM_EC_STEP_HEIGHT,
   FSM_ST_MACHINE = 0x4500.
6. FLOCK = 0xAA55; FVREADCT, FVHVCT3 = 0, FBSTROBES = 0x10104,
   FPSTROBES = 0x103, FBMODE = 0, FTCR = 0, FVNVCT, FVSLP, FVWLCT, FSEQPMP,
   FPSTROBES and FBSTROBES again; FLOCK = 0.
7. FSM_WR_ENA = 2.

### Fapi_setActiveFlashBank(bank)

1. FMAC.BANK = bank, read back to check.
2. FSM_WR_ENA = 5; from that bank's OTP, scaled with that bank's FCLK:
   FSM_PRG_PW, FSM_ERA_PW, FSM_EX_VAL.EXE_VALD, FSM_P_OH, FSM_ERA_OH,
   FSM_PE_VH.PGM_VH; unscaled: FSM_PRG_PUL.BEG_EC_LEVEL,
   FSM_ERA_PUL.MAX_ERA_PUL.
3. FLOCK = 0xAA55; FVHVCT1.VHVCT_E, FVHVCT1.VHVCT_PV, FVHVCT2.VHVCT_P;
   FLOCK = 0.
4. FSM_WR_ENA = 2.

### Fapi_enableMainBankSectors(mask) / Fapi_enableEepromBankSectors(lo, hi)

`mask` is limited to NumberOfSectors bits.

Main bank: FBPROT.PROTL1DIS = 1; FSM_WR_ENA = 5; FBSE = mask;
FSM_SECTOR1 = (~mask & 0xffff) << 16; FSM_WR_ENA = 2; FBPROT.PROTL1DIS = 0.

Bank 7: FBPROT.PROTL1DIS = 1; FSM_WR_ENA = 5; FBSE = mask (0xffff if more
than 16 sectors); FSM_SECTOR = 0xffff0000 ^ (lo << 16); FSM_SECTOR1 = ~lo;
FSM_SECTOR2 = ~hi (sectors 32 and up, else 0xffffffff); FSM_WR_ENA = 2;
FBPROT.PROTL1DIS = 0.

### Erase sector

ClearStatus; FADDR = sector address; EraseSector; wait for BUSY to clear;
FMSTAT error bits must be 0.

### Program

The FSM never generates ECC by itself: every PROGRAM operation writes the
ECC bytes in FWPWRITE_ECC along with the data (0xFF leaves the ECC erased).
Per row of the bank width (16 bytes for banks 0/1, 8 for bank 7):
ClearStatus; FADDR = address; write the data into FWPWRITE0..; write the ECC
of each 64-bit word n of the row into FWPWRITE_ECC byte `n ^ 3`;
ProgramData; wait for BUSY to clear; check FMSTAT. Partial rows put the
bytes at FWPWRITE offset `addr & (width - 1)`.

Fapi_issueProgrammingCommand in Fapi_AutoEccGeneration mode computes the
ECC with Fapi_calculateEcc; Fapi_DataOnly leaves FWPWRITE_ECC alone, and
Fapi_DataAndEcc / Fapi_EccOnly take the caller's ECC bytes. Data programmed
without ECC verifies fine, but faults as soon as the CPU enables flash ECC
checking (ACTLR.ATCMPCEN): the first fetch takes a prefetch abort.

The ECC of all-ones data is not 0xFF for almost every address (2 of 71
sampled addresses), so erased flash does not pass the ECC check. A row of
all 0xFF that is part of an image (padding, constant data) still has to be
programmed, or reading it with ECC checking enabled takes a data abort.

### ECC calculation (Fapi_calculateEcc)

FEMU_ADDR = address of the 64-bit word, FEMU_DMSW = the word at the lower
address, FEMU_DLSW = the next word, then read FEMU_ECC[7:0]. Checked against
the customer OTP of an RM42L432, which was programmed with ECC. In the ECC
regions (0xF0400000 etc.) the byte for 64-bit word n is likewise at byte
`n ^ 3` of each 32-bit word.

## Other CCS target programs

* `InitRuncode` - sets up exception stacks and handlers that, on a data abort
  from a RAM or flash ECC error, clear the error in the RAM/flash wrapper and
  in the ESM and return, so that reads of uninitialized RAM or unprogrammed
  ECC do not stop the flash programmer.
* `StartDevice`, `wr_pll`, `ProfDevice` - PLL setup and clock measurement
  with the DCC against the LPO, used by CCS to pick and check HCLK.

## Clock

HCLK = GCLK on these devices. GHVSRC[3:0] selects the source: 0 = OSCIN,
1 = PLL1. PLL1: `f = OSCIN * (PLLMUL / 256 + 1) / ((REFCLKDIV + 1) *
(ODPLL + 1) * (PLLDIV + 1))`, from PLLCTL1 (0xFFFFFF70: PLLDIV[28:24],
REFCLKDIV[21:16], PLLMUL[15:0]) and PLLCTL2 (0xFFFFFF74: ODPLL[11:9]).
