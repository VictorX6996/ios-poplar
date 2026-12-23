/*
 * Milestone 4: act as iBoot for xnu.
 *
 * Accepts the SWEETXNU payload either appended behind _end in the kernel
 * Image (topaz style, for bootloaders that drop the boot.img ramdisk) or
 * in the initrd /chosen property (flame style).
 */
#include <stdint.h>
#include "fdt.h"
#include "loader.h"
#include "ramlog.h"
#include "log.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

extern char _end[];

static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++)
		d[i] = 0;
}

static int lz4_decode(uint8_t *dst, uint64_t capacity, const uint8_t *src,
    uint64_t length, uint64_t *written)
{
	uint64_t in = 0, out = 0;
	while (in < length) {
		uint8_t token = src[in++];
		uint64_t literal = token >> 4, match = token & 15;
		if (literal == 15) {
			uint8_t c;
			do {
				if (in >= length) return 0;
				c = src[in++];
				if (literal > capacity || c > capacity - literal) return 0;
				literal += c;
			} while (c == 255);
		}
		if (literal > length - in || literal > capacity - out) return 0;
		for (uint64_t i = 0; i < literal; i++) dst[out++] = src[in++];
		if (in == length) break;
		if (length - in < 2) return 0;
		uint64_t offset = src[in] | ((uint64_t)src[in + 1] << 8);
		in += 2;
		if (!offset || offset > out) return 0;
		if (match == 15) {
			uint8_t c;
			do {
				if (in >= length) return 0;
				c = src[in++];
				if (match > capacity || c > capacity - match) return 0;
				match += c;
			} while (c == 255);
		}
		match += 4;
		if (match > capacity - out) return 0;
		for (uint64_t i = 0; i < match; i++) {
			dst[out] = dst[out - offset];
			out++;
		}
	}
	*written = out;
	return 1;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

int loader_has_payload(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;
	if (fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) &&
	    fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end) && rd_end > rd_start) {
		for (uintptr_t a = rd_start; a + 8 <= rd_end && a < rd_start + 0x40000; a++) {
			if (magic_ok((const char *)a))
				return 1;
		}
	}
	uintptr_t emb = ((uintptr_t)_end + 0xfff) & ~0xfffUL;
	return magic_ok((const char *)emb);
}

const char *loader_boot(uintptr_t dtb, const struct loader_fb *fb)
{
	uint64_t rd_start, rd_end;
	uintptr_t emb = ((uintptr_t)_end + 0xfff) & ~0xfffUL;
	uintptr_t hit = 0;

	if (fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) &&
	    fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end) && rd_end > rd_start) {
		for (uintptr_t a = rd_start; a + 8 <= rd_end; a++) {
			if (magic_ok((const char *)a)) {
				hit = a;
				log_printf("loader: initrd payload @%lx\n", (uint64_t)hit);
				break;
			}
		}
	}
	if (!hit && magic_ok((const char *)emb)) {
		hit = emb;
		log_printf("loader: embedded payload @%lx\n", (uint64_t)emb);
	}
	if (!hit)
		return "no valid SWEETXNU payload found";
	if (hit != rd_start) {
		uintptr_t dst = (rd_start + 7) & ~7UL;
		volatile uint8_t *d = (volatile uint8_t *)dst;
		volatile const uint8_t *src = (volatile const uint8_t *)hit;
		for (uint64_t i = 0; i < rd_end - hit; i++)
			d[i] = src[i];
		rd_end = dst + (rd_end - hit);
		rd_start = dst;
	}
	const struct payload *p = (const struct payload *)rd_start;
	if ((p->version != 1 && p->version != 2) || (p->adt_off & 7) || (rd_start & 7))
		return "bad payload header";

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;
	log_printf("loader: phys %lx size %lx virt %lx entry %lx\n", p->phys_base, p->mem_size,
		   p->virt_base, p->entry_va);

	if (rd_start < p->phys_base + p->mem_size && rd_start >= p->phys_base)
		return "ramdisk overlaps kernel memory";

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		uint64_t file_size = s->file_size;
		if (s->file_off > rd_end - rd_start || file_size > rd_end - rd_start - s->file_off)
			return "payload segment out of bounds";
		if (p->version == 2 && i + 1 == p->nsegs) {
			if (!lz4_decode((uint8_t *)dst, s->vmsize,
			    (const uint8_t *)(rd_start + s->file_off), file_size, &file_size))
				return "bad compressed stage";
		} else {
			if (file_size > s->vmsize) return "payload segment too large";
			copy64(dst, rd_start + s->file_off, file_size);
		}
		if (s->vmsize > file_size)
			zero64(dst + ((file_size + 7) & ~7UL), s->vmsize - ((file_size + 7) & ~7UL));
	}
	log_printf("loader: %u segments, end %lx\n", p->nsegs, p->kernel_end + pa_of_va_base);

	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, rd_start + p->adt_off, p->adt_size);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = fb->base;
	ba->Video.v_display = fb->base != 0;
	ba->Video.v_rowBytes = fb->stride;
	ba->Video.v_width = fb->width;
	ba->Video.v_height = fb->height;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;
	log_printf("loader: boot_args %lx top %lx\n", (uint64_t)ba_pa, (uint64_t)top);

	uint64_t ring_va, total_va;
	__builtin_memcpy(&ring_va, &p->cmdline[BOOT_LINE_LENGTH - 16], 8);
	__builtin_memcpy(&total_va, &p->cmdline[BOOT_LINE_LENGTH - 8], 8);
	if (ring_va && total_va)
		ramlog_arm(ring_va + pa_of_va_base, total_va + pa_of_va_base);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	log_printf("loader: jump %lx\n", (uint64_t)entry_pa);
	if (fb->before_jump)
		fb->before_jump();

	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
}
