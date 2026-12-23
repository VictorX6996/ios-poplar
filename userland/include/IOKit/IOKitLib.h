/*
 * Minimal IOKitLib.h ABI shim for cross-compiling against stock Xcode iPhoneOS.sdk,
 * which ships IOKit.tbd but omits public IOKit headers.
 */
#ifndef POPLAR_IOKIT_IOKITLIB_H
#define POPLAR_IOKIT_IOKITLIB_H

#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef mach_port_t io_object_t;
typedef io_object_t io_registry_entry_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef uint32_t IOOptionBits;

#ifndef kIOMainPortDefault
#define kIOMainPortDefault      ((mach_port_t)0)
#endif
#ifndef kIOMapAnywhere
#define kIOMapAnywhere          ((IOOptionBits)0x00000001u)
#endif

#ifndef kIOReturnSuccess
#define kIOReturnSuccess        ((kern_return_t)0)
#endif
#ifndef kIOReturnNoMemory
#define kIOReturnNoMemory       ((kern_return_t)0xe00002bd)
#endif
#ifndef kIOReturnBadArgument
#define kIOReturnBadArgument    ((kern_return_t)0xe00002c2)
#endif
#ifndef kIOReturnUnsupported
#define kIOReturnUnsupported    ((kern_return_t)0xe00002c7)
#endif
#ifndef kIOReturnBusy
#define kIOReturnBusy           ((kern_return_t)0xe00002d5)
#endif
#ifndef kIOReturnTimeout
#define kIOReturnTimeout        ((kern_return_t)0xe00002d6)
#endif
#ifndef kIOReturnNotFound
#define kIOReturnNotFound       ((kern_return_t)0xe00002f0)
#endif

CFMutableDictionaryRef IOServiceMatching(const char *name);
io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
#define IO_OBJECT_NULL MACH_PORT_NULL
kern_return_t IOObjectRetain(io_object_t object);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t entry, uint64_t *identifier);
kern_return_t IOObjectRelease(io_object_t object);
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator,
    IOOptionBits options);
kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
    size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
    mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options);
kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
    mach_vm_address_t atAddress);

#ifdef __cplusplus
}
#endif

#endif
