/*
 * poplar_gic.c - GICv3 shared peripheral interrupts (SPIs) for drivers of the SWEET/poplar kernel.
 *
 * pexpert/arm/pe_fiq.c brings up the CPU interface, the redistributor and the architected timer
 * and sleh_irq() hands every other interrupt to cdp->interrupt_handler, which nobody installs.
 * This file gives the Wi-Fi copy engines (SPIs 413..418 and 420..425 of qcom,icnss@18800000,
 * INTIDs 445..450 and 452..457) a way in: gic_v3_spi_attach() routes the interrupt to the calling
 * processor, and sweet_gic_spi_dispatch() (called from sleh_irq() for INTIDs that are not the
 * timer or an IPI) runs the handler in interrupt context. A handler masks its interrupt with
 * gic_v3_spi_mask() (the SPIs are level-triggered) and unmasks it again when the device is serviced.
 *
 * Shapes follow the Raphael reference (HeliumStudio-Dev/hackios-xnu-kernel gic_v3_irq.c).
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <kern/locks.h>
#include <arm64/proc_reg.h>
#include <mach/mach_types.h>
#include <mach/kern_return.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/pmap.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern vm_offset_t pe_arm_get_soc_base_phys(void);

#define GICD_CTLR               0x0000u
#define GICD_CTLR_RWP           (1u << 31)
#define GICD_IGROUPR(n)         (0x0080u + 4u * (n))
#define GICD_ISENABLER(n)       (0x0100u + 4u * (n))
#define GICD_ICENABLER(n)       (0x0180u + 4u * (n))
#define GICD_ICPENDR(n)         (0x0280u + 4u * (n))
#define GICD_IPRIORITYR(n)      (0x0400u + 4u * (n))
#define GICD_ICFGR(n)           (0x0c00u + 4u * (n))
#define GICD_IROUTER(i)         (0x6000u + 8u * (i))

#define GIC_SPI_MIN             32u
#define GIC_SPI_MAX             1020u
#define GIC_SPI_SLOTS           32u
#define GIC_SPI_PRIORITY        0xa0u

struct poplar_gic_spi {
	uint32_t intid;                         /* 0: a free slot; written last when attaching */
	void   (*handler)(void *context, uint32_t intid);
	void    *context;
	uint64_t count;
};

static struct poplar_gic_spi poplar_spi[GIC_SPI_SLOTS];
static vm_offset_t poplar_gicd;
static LCK_GRP_DECLARE(poplar_gic_grp, "poplar-gic");
static LCK_MTX_DECLARE(poplar_gic_lock, &poplar_gic_grp);

static inline uint32_t
gicd_rd(uint32_t off)
{
	return *(volatile uint32_t *)(poplar_gicd + off);
}

static inline void
gicd_wr(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(poplar_gicd + off) = value;
}

static void
gicd_wait_rwp(void)
{
	for (unsigned i = 0; i < 1000000u && (gicd_rd(GICD_CTLR) & GICD_CTLR_RWP); i++) {
		__asm__ volatile ("yield");
	}
}

static bool
poplar_gic_map(void)
{
	DTEntry entry;
	const void *prop = NULL;
	unsigned int size = 0;

	if (poplar_gicd != 0) {
		return true;
	}
	if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) == kSuccess &&
	    SecureDTGetProperty(entry, "reg", &prop, &size) == kSuccess && size >= 2 * sizeof(uint64_t)) {
		const uint64_t *reg = (const uint64_t *)prop;
		poplar_gicd = ml_io_map_unmappable((vm_offset_t)(pe_arm_get_soc_base_phys() + reg[0]), (vm_size_t)reg[1], VM_WIMG_IO);
	} else {
		poplar_gicd = ml_io_map_unmappable(0x17a00000u, 0x10000u, VM_WIMG_IO);         /* msm8998 interrupt-controller@17a00000 */
	}
	return poplar_gicd != 0;
}

static struct poplar_gic_spi *
poplar_gic_find(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_SLOTS; i++) {
		if (__atomic_load_n(&poplar_spi[i].intid, __ATOMIC_ACQUIRE) == intid) {
			return &poplar_spi[i];
		}
	}
	return NULL;
}

kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
void gic_v3_spi_detach(uint32_t intid);
uint64_t gic_v3_spi_count(uint32_t intid);
bool sweet_gic_spi_dispatch(uint32_t intid);

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	struct poplar_gic_spi *slot = NULL;
	uint32_t n = intid / 32u, bit = 1u << (intid % 32u);
	uint32_t reg, shift, mpidr_lo, mpidr_hi;
	uint64_t mpidr;

	if (intid < GIC_SPI_MIN || intid >= GIC_SPI_MAX || handler == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	lck_mtx_lock(&poplar_gic_lock);
	if (!poplar_gic_map()) {
		lck_mtx_unlock(&poplar_gic_lock);
		return KERN_FAILURE;
	}
	if (poplar_gic_find(intid) != NULL) {
		lck_mtx_unlock(&poplar_gic_lock);
		return KERN_NAME_EXISTS;
	}
	for (unsigned i = 0; i < GIC_SPI_SLOTS; i++) {
		if (poplar_spi[i].intid == 0) {
			slot = &poplar_spi[i];
			break;
		}
	}
	if (slot == NULL) {
		lck_mtx_unlock(&poplar_gic_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	slot->handler = handler;
	slot->context = context;
	slot->count = 0;

	/* disabled and not pending while it is set up */
	gicd_wr(GICD_ICENABLER(n), bit);
	gicd_wait_rwp();
	gicd_wr(GICD_ICPENDR(n), bit);
	/* Group 1 (the non-secure side may not be allowed to write this; TrustZone's default is Group 1 NS) */
	gicd_wr(GICD_IGROUPR(n), gicd_rd(GICD_IGROUPR(n)) | bit);
	/* priority */
	reg = GICD_IPRIORITYR(intid / 4u);
	shift = (intid % 4u) * 8u;
	gicd_wr(reg, (gicd_rd(reg) & ~(0xffu << shift)) | (GIC_SPI_PRIORITY << shift));
	/* trigger: 2 bits per interrupt, 0b10 = edge, 0b00 = level */
	reg = GICD_ICFGR(intid / 16u);
	shift = (intid % 16u) * 2u;
	gicd_wr(reg, (gicd_rd(reg) & ~(3u << shift)) | ((edge ? 2u : 0u) << shift));
	/* route to this processor (ARE_NS is set by pe_init_fiq()) */
	mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	mpidr_lo = (uint32_t)(mpidr & 0x00ffffffu);
	mpidr_hi = (uint32_t)((mpidr >> 32) & 0xffu);
	gicd_wr(GICD_IROUTER(intid), mpidr_lo);
	gicd_wr(GICD_IROUTER(intid) + 4u, mpidr_hi);
	__asm__ volatile ("dsb sy" ::: "memory");
	gicd_wait_rwp();

	__atomic_store_n(&slot->intid, intid, __ATOMIC_RELEASE);        /* the handler may be called from here on once unmasked */
	lck_mtx_unlock(&poplar_gic_lock);
	return KERN_SUCCESS;
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (poplar_gicd == 0 || intid < GIC_SPI_MIN || intid >= GIC_SPI_MAX) {
		return;
	}
	gicd_wr(GICD_ICENABLER(intid / 32u), 1u << (intid % 32u));
	__asm__ volatile ("dsb sy" ::: "memory");
	gicd_wait_rwp();
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (poplar_gicd == 0 || intid < GIC_SPI_MIN || intid >= GIC_SPI_MAX) {
		return;
	}
	gicd_wr(GICD_ISENABLER(intid / 32u), 1u << (intid % 32u));
	__asm__ volatile ("dsb sy" ::: "memory");
}

void
gic_v3_spi_detach(uint32_t intid)
{
	struct poplar_gic_spi *slot;

	if (poplar_gicd == 0) {
		return;
	}
	gic_v3_spi_mask(intid);
	lck_mtx_lock(&poplar_gic_lock);
	gicd_wait_rwp();
	slot = poplar_gic_find(intid);
	if (slot != NULL) {
		__atomic_store_n(&slot->intid, 0u, __ATOMIC_RELEASE);
		slot->handler = NULL;
		slot->context = NULL;
	}
	lck_mtx_unlock(&poplar_gic_lock);
}

uint64_t
gic_v3_spi_count(uint32_t intid)
{
	struct poplar_gic_spi *slot = poplar_gic_find(intid);

	return slot != NULL ? slot->count : 0;
}

/* From sleh_irq(), in interrupt context, with the interrupt not yet ended. */
bool
sweet_gic_spi_dispatch(uint32_t intid)
{
	struct poplar_gic_spi *slot;
	void (*handler)(void *, uint32_t);

	if (intid < GIC_SPI_MIN || intid >= GIC_SPI_MAX) {
		return false;
	}
	slot = poplar_gic_find(intid);
	if (slot == NULL) {
		return false;
	}
	handler = slot->handler;
	slot->count++;
	if (handler != NULL) {
		handler(slot->context, intid);
	} else {
		gic_v3_spi_mask(intid);
	}
	return true;
}
#endif /* SWEET */
