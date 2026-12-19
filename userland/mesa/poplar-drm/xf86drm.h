/*
 * libdrm xf86drm.h stand-in for Mesa freedreno on Darwin/poplar.
 * Requests go to the kernel's PoplarGPU (or RedwoodGPU) IOKit user client
 * in iokit/Kernel/arm/PoplarGPU.cpp using Linux msm DRM 1.7 ABI structs.
 */
#ifndef POPLAR_XF86DRM_H
#define POPLAR_XF86DRM_H

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "drm-uapi/drm.h"

#define DRM_NODE_PRIMARY        0
#define DRM_NODE_RENDER         2
#define DRM_CLOEXEC             O_CLOEXEC
#define DRM_RDWR                O_RDWR

typedef struct _drmVersion {
	int version_major, version_minor, version_patchlevel;
	int name_len;
	char *name;
	int date_len;
	char *date;
	int desc_len;
	char *desc;
} drmVersion, *drmVersionPtr;

int drmOpenWithType(const char *name, const char *busid, int type);
int drmIoctl(int fd, unsigned long request, void *arg);
int drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size);
int drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size);
drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr version);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);

/*
 * IOSurface IDs are passed where freedreno expects a PRIME dmabuf fd
 * (see poplar_drm_surface() and drmPrimeFDToHandle()).
 */
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int surface, uint32_t *handle);
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);

/* Buffer memory mapping via IOConnectMapMemory64 (freedreno_bo.c is patched to call these). */
void *poplar_drm_map(int fd, uint32_t handle, uint64_t size);
void poplar_drm_unmap(int fd, uint32_t handle, void *address);

/*
 * Zero-copy IOSurface description / import request matching struct poplar_surface
 * in iokit/Kernel/arm/PoplarGPU.cpp (selector 0x7e).
 */
struct poplar_drm_surface {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset, row_bytes;
	uint32_t width, height, pixel_format, planes;
};
int poplar_drm_surface(int fd, struct poplar_drm_surface *surface);

#endif
