/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * TI Hercules F021 flash programming loop (ARM state, little-endian).
 *
 * The host side (src/flash/nor/f021.c) configures the flash state machine
 * timing, selects the bank and enables the sectors before running this.
 * This loop feeds one bank row at a time into the FSM write buffer, computes
 * the ECC byte of each 64-bit word with the FEMU ECC calculator (as
 * Fapi_issueProgrammingCommand does in Fapi_AutoEccGeneration mode) and
 * issues PROGRAM commands.
 *
 * In:
 *   r0 = flash destination address (row aligned)
 *   r1 = source buffer in RAM (word aligned)
 *   r2 = byte count (multiple of the row width)
 *   r3 = row width in bytes (16 for main banks, 8 for the EEPROM bank)
 * Out:
 *   r0 = address of the failing row (or end address on success)
 *   r4 = 0 on success, otherwise FMSTAT of the failing operation
 *
 * Clobbers r5-r11.
 */

	.text
	.arm
	.arch armv7-r
	.syntax unified

#define FMC_BASE	0xfff87000
#define FEMU_DLSW	0x058
#define FEMU_DMSW	0x05c
#define FEMU_ECC	0x060
#define FEMU_ADDR	0x068
#define FMSTAT		0x054
#define FADDR		0x110
#define FWPWRITE0	0x120
#define FWPWRITE_ECC	0x140
#define FSM_COMMAND	0x20c
#define FSM_WR_ENA	0x288
#define FSM_EXECUTE	0x2b4

#define FMSTAT_BUSY	0x100
/* SLOCK | VOLTSTAT | CSTAT | INVDAT | EV | PGV | ILA */
#define FMSTAT_ERR	0x5439
#define CMD_PROGRAM	0x02
#define CMD_CLEAR_STATUS	0x10

	.global _start
_start:
	cpsid	if
	ldr	r5, =FMC_BASE
	ldr	r10, =FMSTAT_ERR

row:
	/* skip rows that are all 0xff: they are already in the erased state */
	mov	r6, #0
	mvn	r9, #0
1:	ldr	r7, [r1, r6]
	and	r9, r9, r7
	add	r6, r6, #4
	cmp	r6, r3
	bne	1b
	cmn	r9, #1
	beq	next

	/* wait for the FSM to become idle */
2:	ldr	r4, [r5, #FMSTAT]
	tst	r4, #FMSTAT_BUSY
	bne	2b

	mov	r6, #CMD_CLEAR_STATUS
	bl	fsm_cmd

	str	r0, [r5, #FADDR]
	add	r7, r5, #FWPWRITE0
	mov	r6, #0
3:	ldr	r8, [r1, r6]
	str	r8, [r7, r6]
	add	r6, r6, #4
	cmp	r6, r3
	bne	3b

	/*
	 * ECC of each 64-bit word: FEMU_ADDR = address, FEMU_DMSW = word at
	 * the lower address, FEMU_DLSW = the next one. Word n of the row goes
	 * to FWPWRITE_ECC byte n ^ 3.
	 */
	mov	r6, #0
5:	add	r8, r0, r6
	str	r8, [r5, #FEMU_ADDR]
	ldr	r8, [r1, r6]
	str	r8, [r5, #FEMU_DMSW]
	add	r9, r6, #4
	ldr	r8, [r1, r9]
	str	r8, [r5, #FEMU_DLSW]
	ldr	r8, [r5, #FEMU_ECC]
	lsr	r9, r6, #3
	eor	r9, r9, #3
	add	r11, r5, #FWPWRITE_ECC
	strb	r8, [r11, r9]
	add	r6, r6, #8
	cmp	r6, r3
	bne	5b

	mov	r6, #CMD_PROGRAM
	bl	fsm_cmd

4:	ldr	r4, [r5, #FMSTAT]
	tst	r4, #FMSTAT_BUSY
	bne	4b
	tst	r4, r10
	bne	exit

next:
	add	r0, r0, r3
	add	r1, r1, r3
	subs	r2, r2, r3
	bne	row
	mov	r4, #0

	.global exit
exit:
	b	exit

/* issue FSM command r6; clobbers r8 */
fsm_cmd:
	mov	r8, #5
	str	r8, [r5, #FSM_WR_ENA]
	str	r6, [r5, #FSM_COMMAND]
	mov	r8, #0x15
	strb	r8, [r5, #FSM_EXECUTE]
	mov	r8, #2
	str	r8, [r5, #FSM_WR_ENA]
	bx	lr

	.ltorg
