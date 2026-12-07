/*******************************************************************************
devScaler_SIS3803.c
Device-support routines for the Struck/SIS SIS3803 16-channel, 32-bit VME
latching scaler/counter.

Modeled on devScaler_VS.c (Joerger VS scaler device support, same directory).
Both are direct-register-read VME scalers with an identical 0x800-byte
per-card address footprint and the same "loop over N channels, read 32 bits
each" readout pattern -- the SIS3803 register offsets and control-register
bit layout are simply different.

Unlike the Joerger VS, the SIS3803 has NO onboard timed-gate/preset-count
hardware and no counter-load/count-down capability (confirmed against the
full SIS3803 User Manual, SIS GmbH, rev 1.2): channels are pure up-counters,
clear-to-zero only, overflow only at the natural fixed 32-bit wrap. So this
driver does no timing logic at all -- arm/disarm map straight to the
hardware's global count enable/disable, and write_preset is a no-op.
Precise timed counts are meant to come from external hardware gating the
front-panel INH input (Section 14 of the manual) from a delay/pulse
generator, same as how Joerger-VS-based scalers are commonly used in
practice anyway.
*******************************************************************************/
#define VERSION 1.0

#ifdef HAS_IOOPS_H
#include        <basicIoOps.h>
#endif

typedef unsigned int uint32;
typedef unsigned short uint16;
#include <errlog.h>
#ifdef vxWorks
#include	<epicsExit.h>
extern int logMsg(char *fmt, ...);
#else
#define logMsg(...) errlogPrintf(__VA_ARGS__)
#endif

#ifndef OK
#define OK      0
#endif

#ifndef ERROR
#define ERROR   -1
#endif

#include	<stdlib.h>
#include	<stdio.h>
#include	<string.h>

#include	<epicsExport.h>
#include	<errlog.h>
#include	<devLib.h>
#include	<alarm.h>
#include	<dbDefs.h>
#include	<dbAccess.h>
#include	<dbCommon.h>
#include	<dbScan.h>
#include	<dbEvent.h>
#include	<recGbl.h>
#include	<recSup.h>
#include	<devSup.h>
#include	<drvSup.h>
#include	<special.h>
#include	<callback.h>

#include	"scalerRecord.h"
#include	"devScaler.h"

#include	<iocsh.h>
#include <epicsStdio.h>

/*** Debug support ***/
#ifdef NODEBUG
#define STATIC static
#define Debug(l,FMT,V) ;
#define Debug2(l,FMT,V1,V2) ;
#else
#define STATIC
#define Debug(l,FMT,V) {  if(l <= devScaler_SIS3803Debug) \
			{ printf("%s(%d):",__FILE__,__LINE__); \
			  printf(FMT,V); } }
#define Debug2(l,FMT,V1,V2) {  if(l <= devScaler_SIS3803Debug) \
			{ printf("%s(%d):",__FILE__,__LINE__); \
			  printf(FMT,V1,V2); } }
#endif
volatile int devScaler_SIS3803Debug=0;

#define NUM_CHANNELS					16
#define CARD_ADDRESS_SPACE				0x800

/* Register offsets, from the SIS3803 User Manual (SIS GmbH, rev 1.2), section 7.3 */
#define CSR_OFFSET						0x000	/* Control (W) / Status (R) register */
#define ID_IRQ_OFFSET					0x004	/* Module ID (R) / IRQ vector+level+enable (R/W) */
#define COUNT_DISABLE_REG_OFFSET		0x00C	/* per-channel selective count disable (W) */
#define CLEAR_ALL_OFFSET				0x020	/* KA: clear all counters and overflow bits */
#define CLOCK_SHADOW_OFFSET			0x024	/* KA: latch all channels into shadow register */
#define COUNT_ENABLE_OFFSET				0x028	/* KA: global count enable */
#define COUNT_DISABLE_OFFSET			0x02C	/* KA: global count disable */
#define RESET_OFFSET					0x060	/* KA: global reset */
#define READ_SHADOW_BASE				0x200	/* R: shadow register, N*4, does NOT latch */
#define OVERFLOW_1_8_OFFSET				0x380
#define OVERFLOW_9_16_OFFSET			0x3A0

/* Status register bits (0x000, read side) */
#define STATUS_GLOBAL_COUNT_ENABLE		0x8000	/* bit 15 */
#define STATUS_GENERAL_OVERFLOW		0x4000	/* bit 14 */

/* Module ID and IRQ register (0x004): module number occupies bits 16-31 */
#define ID_MODULE_NUMBER_SHIFT			16
#define ID_MODULE_NUMBER_SIS3803		0x3803

static void writeReg32(volatile char *a32, int offset, uint32 value)
{
#ifdef HAS_IOOPS_H
	out_be32((volatile void*)(a32+offset), value);
#else
	volatile uint32 *reg;
	Debug(16,"devScaler_SIS3803: writing 0x%08x\n", value);
	reg = (volatile uint32 *)(a32+offset);
	*reg = value;
#endif
}

static uint32 readReg32(volatile char *a32, int offset)
{
#ifdef HAS_IOOPS_H
	return in_be32((volatile void*)(a32+offset));
#else
	volatile uint32 *reg;
	uint32 value;

	reg = (volatile uint32 *)(a32+offset);
	value = *reg;
	Debug(15,"devScaler_SIS3803: read 0x%08x\n", value);
	return(value);
#endif
}

/* Any value may be written to a "key address" (KA) register -- the write
 * itself is the command, the data is ignored by the hardware. */
#define keyWrite(addr,offset) writeReg32((addr),(offset),0)

STATIC long scalerSIS3803_total_cards;
STATIC long scalerSIS3803_num_cards = 0;
STATIC char *scalerSIS3803_addrs = (char *)0xd000;

STATIC struct scalerSIS3803_state {
	int card_exists;
	int card_in_use;
	unsigned int ident;		/* module ID + version, from 0x004 */
	volatile char *localAddr;	/* address of this card */
	int done;			/* 1: not counting; 0: counting (armed) */
	scalerRecord *psr;
} **scalerSIS3803_state = 0;

typedef struct {
	int card;
} devScalerPvt;

/* device-support entry table */
STATIC long scalerSIS3803_report(int level);
STATIC long scalerSIS3803_init(int after);
STATIC long scalerSIS3803_init_record(scalerRecord *psr, CALLBACK *pcallback);
#define scalerSIS3803_get_ioint_info NULL
STATIC long scalerSIS3803_reset(scalerRecord *psr);
STATIC long scalerSIS3803_read(scalerRecord *psr, long *val);
STATIC long scalerSIS3803_write_preset(scalerRecord *psr, int signal, long val);
STATIC long scalerSIS3803_arm(scalerRecord *psr, int val);
STATIC long scalerSIS3803_done(scalerRecord *psr);
void SIS3803Setup(int num_cards, int addrs);
void SIS3803_regShow(int card);

static int scalerSIS3803_card_exists(int card)
{
	return card >= 0 && card < scalerSIS3803_num_cards &&
	    scalerSIS3803_state != NULL && scalerSIS3803_state[card] != NULL &&
	    scalerSIS3803_state[card]->card_exists;
}

SCALERDSET devScaler_SIS3803 = {
	7,
	(DEVSUPFUN)scalerSIS3803_report,
	(DEVSUPFUN)scalerSIS3803_init,
	(DEVSUPFUN)scalerSIS3803_init_record,
	scalerSIS3803_get_ioint_info,
	(DEVSUPFUN)scalerSIS3803_reset,
	(DEVSUPFUN)scalerSIS3803_read,
	(DEVSUPFUN)scalerSIS3803_write_preset,
	(DEVSUPFUN)scalerSIS3803_arm,
	(DEVSUPFUN)scalerSIS3803_done
};
epicsExportAddress(dset, devScaler_SIS3803);

/**************************************************
* scalerSIS3803_report()
***************************************************/
STATIC long scalerSIS3803_report(int level)
{
	int card;

	if (scalerSIS3803_num_cards <= 0) {
		printf("    No SIS3803 scaler cards configured.\n");
	} else {
		for (card = 0; card < scalerSIS3803_num_cards; card++) {
			if (scalerSIS3803_state[card] && scalerSIS3803_state[card]->card_exists) {
				printf("    SIS3803 card %d @ %p, id: 0x%08x %s\n",
					card,
					scalerSIS3803_state[card]->localAddr,
					scalerSIS3803_state[card]->ident,
					scalerSIS3803_state[card]->card_in_use ? "(in use)": "(NOT in use)");
			} else {
				printf("    SIS3803 card %d: configured but NOT FOUND at init (no response/module ID mismatch)\n",
					card);
			}
		}
	}
	return (0);
}

/***************************************************
* scalerSIS3803_init()
****************************************************/
STATIC long scalerSIS3803_init(int after)
{
	volatile char *localAddr;
	unsigned long status;
	char *baseAddr;
	int card;
	uint32 probeValue = 0;

	Debug(2,"scalerSIS3803_init(): entry, after = %d\n", after);
	if (after || (scalerSIS3803_num_cards == 0)) return(0);

	if (scalerSIS3803_state == NULL) {
		scalerSIS3803_state = (struct scalerSIS3803_state **)
			calloc(1, scalerSIS3803_num_cards * sizeof(struct scalerSIS3803_state *));
		for (card=0; card<scalerSIS3803_num_cards; card++) {
			scalerSIS3803_state[card] = (struct scalerSIS3803_state *)
				calloc(1, sizeof(struct scalerSIS3803_state));
		}
	}

	scalerSIS3803_total_cards = 0;
	for (card=0; card<scalerSIS3803_num_cards; card++) {
		baseAddr = (char *)(scalerSIS3803_addrs + card*CARD_ADDRESS_SPACE);

		status = devRegisterAddress(__FILE__, atVMEA16, (size_t)baseAddr,
			CARD_ADDRESS_SPACE, (volatile void **)&localAddr);
		if (!RTN_SUCCESS(status)) {
			errPrintf(status, __FILE__, __LINE__,
				"Can't register 2048-byte block in VME A16 at address %p\n", baseAddr);
			return (ERROR);
		}

		if (devReadProbe(4,(volatile void *)(localAddr+CSR_OFFSET),(void*)&probeValue)) {
			printf("scalerSIS3803_init: no card at %p\n", localAddr);
			continue;
		}

		scalerSIS3803_state[card]->localAddr = localAddr;
		scalerSIS3803_state[card]->ident = readReg32(localAddr, ID_IRQ_OFFSET);

		if ((scalerSIS3803_state[card]->ident >> ID_MODULE_NUMBER_SHIFT) != ID_MODULE_NUMBER_SIS3803) {
			errPrintf(status, __FILE__, __LINE__,
				"scalerSIS3803_init: card at %p reports module id 0x%x, expected 0x%x -- not trusting it\n",
				localAddr, scalerSIS3803_state[card]->ident >> ID_MODULE_NUMBER_SHIFT,
				ID_MODULE_NUMBER_SIS3803);
			scalerSIS3803_state[card]->card_exists = 0;
			continue;
		}

		/* global reset: clears counters, overflow bits, and IRQ/broadcast config
		 * to power-up defaults.  Only done here at init, not on every record
		 * reset() call -- see scalerSIS3803_reset(). */
		keyWrite(localAddr, RESET_OFFSET);

		scalerSIS3803_state[card]->card_exists = 1;
		scalerSIS3803_state[card]->done = 1;
		scalerSIS3803_total_cards++;
		Debug(2,"scalerSIS3803_init: found card %d @ %p\n", card);
	}

	Debug(3,"scalerSIS3803_init: Total cards = %d\n", scalerSIS3803_total_cards);
	return(0);
}

/***************************************************
* scalerSIS3803_init_record()
*
* No interrupt connection here (unlike devScaler_VS) -- the SIS3803 has no
* end-of-gate IRQ source to connect to.  Overflow/External-Latch-Shadow/Test
* IRQs exist in hardware but aren't needed for basic polled scaler operation
* (the manual makes the same point: "your experiment may not require
* interrupt driven scaler readout").
****************************************************/
STATIC long scalerSIS3803_init_record(scalerRecord *psr, CALLBACK *pcallback)
{
	int card = psr->out.value.vmeio.card;
	devScalerPvt *dpvt;

	switch (psr->out.type) {
	case (VME_IO) : break;
	default:
		recGblRecordError(S_dev_badBus,(void *)psr,
			"devScaler_SIS3803 (init_record) Illegal OUT Bus Type");
		return(S_dev_badBus);
	}

	if (!scalerSIS3803_card_exists(card)) {
		recGblRecordError(S_dev_badCard,(void *)psr,
			"devScaler_SIS3803 (init_record) card does not exist!");
		return(S_dev_badCard);
	}

	if (scalerSIS3803_state[card]->card_in_use) {
		recGblRecordError(S_dev_badSignal,(void *)psr,
			"devScaler_SIS3803 (init_record) card already in use!");
		return(S_dev_badSignal);
	}

	dpvt = (devScalerPvt *)calloc(1, sizeof(devScalerPvt));
	dpvt->card = card;
	psr->dpvt = dpvt;

	scalerSIS3803_state[card]->psr = psr;
	scalerSIS3803_state[card]->card_in_use = 1;
	psr->nch = NUM_CHANNELS;

	return(0);
}

/***************************************************
* scalerSIS3803_reset()
*
* Clears counters and overflow bits only -- NOT the full global reset (that
* would also drop IRQ/broadcast configuration, which we don't want on every
* record-level reset).
****************************************************/
STATIC long scalerSIS3803_reset(scalerRecord *psr)
{
	devScalerPvt *dpvt = psr->dpvt;
	int card = dpvt->card;

	if (!scalerSIS3803_card_exists(card)) return(ERROR);

	keyWrite(scalerSIS3803_state[card]->localAddr, CLEAR_ALL_OFFSET);
	scalerSIS3803_state[card]->done = 1;

	return(0);
}

/***************************************************
* scalerSIS3803_read()
*
* Latch all 16 channels atomically via the clock-shadow key address, then
* read the (now-static) shadow registers -- gives a consistent snapshot
* across channels, same as devScaler_VS's write-clock-then-read pattern.
****************************************************/
STATIC long scalerSIS3803_read(scalerRecord *psr, long *val)
{
	devScalerPvt *dpvt = psr->dpvt;
	int card = dpvt->card;
	volatile char *addr;
	int i, offset;

	if (!scalerSIS3803_card_exists(card)) return(ERROR);
	addr = scalerSIS3803_state[card]->localAddr;

	keyWrite(addr, CLOCK_SHADOW_OFFSET);

	for (i=0, offset=READ_SHADOW_BASE; i < NUM_CHANNELS; i++, offset+=4) {
		val[i] = readReg32(addr, offset);
		Debug(20,"scalerSIS3803_read: chan counts = %ld\n", val[i]);
	}

	return(0);
}

/***************************************************
* scalerSIS3803_write_preset()
*
* The SIS3803 has no hardware preset/gate-duration capability at all (pure
* up-counter, clear-to-zero only -- see file header).  This is a documented
* no-op: a timed count needs external hardware gating the front-panel INH
* input from a delay/pulse generator, not a device-support-level timer.
****************************************************/
STATIC long scalerSIS3803_write_preset(scalerRecord *psr, int signal, long val)
{
	devScalerPvt *dpvt = psr->dpvt;
	int card = dpvt->card;

	if (!scalerSIS3803_card_exists(card)) return(ERROR);
	if (signal >= MAX_SCALER_CHANNELS) return(ERROR);

	Debug2(5,"scalerSIS3803_write_preset: no hardware preset capability; ignoring (signal %d, val %ld)\n",
		signal, val);

	return(0);
}

/***************************************************
* scalerSIS3803_arm()
*
* Pure start/stop -- no gate, no trigger, no IRQ.  A preset-timed count, if
* wanted, is external hardware gating the front-panel INH input; this driver
* doesn't attempt to emulate that in software.
****************************************************/
STATIC long scalerSIS3803_arm(scalerRecord *psr, int val)
{
	devScalerPvt *dpvt = psr->dpvt;
	int card = dpvt->card;
	volatile char *addr;

	if (!scalerSIS3803_card_exists(card)) return(ERROR);
	addr = scalerSIS3803_state[card]->localAddr;

	if (val) {
		keyWrite(addr, CLEAR_ALL_OFFSET);
		keyWrite(addr, COUNT_ENABLE_OFFSET);
		scalerSIS3803_state[card]->done = 0;
	} else {
		keyWrite(addr, COUNT_DISABLE_OFFSET);
		scalerSIS3803_state[card]->done = 1;
	}

	return(0);
}

/***************************************************
* scalerSIS3803_done()
* On the first call to this function after arm(0) (disarm), return 1.
* Else return 0.  (Same convention as devScaler_VS's manual-disarm path --
* the SIS3803 just never has the ISR-driven path VSC also supports.)
****************************************************/
STATIC long scalerSIS3803_done(scalerRecord *psr)
{
	devScalerPvt *dpvt = psr->dpvt;
	int card = dpvt->card;

	if (!scalerSIS3803_card_exists(card)) return(ERROR);

	if (scalerSIS3803_state[card]->done) {
		scalerSIS3803_state[card]->done = 0;
		return(1);
	}
	return(0);
}

/*****************************************************
* SIS3803Setup()
* User (startup file) calls this function to configure us for the hardware.
*****************************************************/
void SIS3803Setup(int num_cards,	/* maximum number of cards in crate */
	int addrs		/* Base Address (0x800-0xf800, 2048-byte boundary) */
)
{
	scalerSIS3803_num_cards = num_cards;
	scalerSIS3803_addrs = (char *)addrs;
}

/* debugging function */
void SIS3803_regShow(int card)
{
	volatile char *addr;

	if (!scalerSIS3803_card_exists(card)) {
		printf("SIS3803_regShow: no such card.\n");
		return;
	}

	addr = scalerSIS3803_state[card]->localAddr;
	printf("SIS3803_regShow: card %d @ %p\n", card, addr);
	printf("  status reg (0x000)  = 0x%08x (count enable=%d, overflow=%d)\n",
		readReg32(addr, CSR_OFFSET),
		(readReg32(addr, CSR_OFFSET) & STATUS_GLOBAL_COUNT_ENABLE) ? 1 : 0,
		(readReg32(addr, CSR_OFFSET) & STATUS_GENERAL_OVERFLOW) ? 1 : 0);
	printf("  id/irq reg (0x004)  = 0x%08x (module id 0x%x)\n",
		readReg32(addr, ID_IRQ_OFFSET),
		readReg32(addr, ID_IRQ_OFFSET) >> ID_MODULE_NUMBER_SHIFT);
	printf("  overflow 1-8 (0x380)  = 0x%08x\n", readReg32(addr, OVERFLOW_1_8_OFFSET));
	printf("  overflow 9-16 (0x3A0) = 0x%08x\n", readReg32(addr, OVERFLOW_9_16_OFFSET));
}

/* Epics iocsh bindings */

static const iocshArg SIS3803Arg0 = {"num_cards", iocshArgInt};
static const iocshArg SIS3803Arg1 = {"addrs",     iocshArgInt};
static const iocshArg* const SIS3803Args[2] = {&SIS3803Arg0, &SIS3803Arg1};
static const iocshFuncDef SIS3803SetupFuncDef = {"SIS3803Setup", 2, SIS3803Args};
static void SIS3803SetupCallFunc(const iocshArgBuf* args)
{
	SIS3803Setup(args[0].ival, args[1].ival);
}

static const iocshArg SIS3803regShowArg0 = {"card", iocshArgInt};
static const iocshArg* const SIS3803regShowArgs[1] = {&SIS3803regShowArg0};
static const iocshFuncDef SIS3803regShowFuncDef = {"SIS3803_regShow", 1, SIS3803regShowArgs};
static void SIS3803regShowCallFunc(const iocshArgBuf* args)
{
	SIS3803_regShow(args[0].ival);
}

void SIS3803Registrar(void)
{
	iocshRegister(&SIS3803SetupFuncDef, &SIS3803SetupCallFunc);
	iocshRegister(&SIS3803regShowFuncDef, &SIS3803regShowCallFunc);
}

epicsExportRegistrar(SIS3803Registrar);
