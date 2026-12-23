#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <sys/sysctl.h>

int metal_device_test(void);

int
metal_device_test(void)
{
	@autoreleasepool {
		char args[4096] = {0};
		size_t size = sizeof(args) - 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0))
			return 1;
		if (![[[NSString stringWithUTF8String:args] componentsSeparatedByCharactersInSet:
		    NSCharacterSet.whitespaceAndNewlineCharacterSet] containsObject:@"metal=1"]) {
			fprintf(stderr, "STAGE10B.2: discovery skipped (metal off)\n");
			return 0;
		}
		NSString *path = @"/System/Library/Extensions/PoplarMetal.bundle";
		NSBundle *bundle = [NSBundle bundleWithPath:path];
		NSString *executable = bundle.executablePath;
		BOOL ready = executable != nil && [[NSFileManager defaultManager] isExecutableFileAtPath:executable];
		fprintf(stderr, "STAGE10B.2: extension bundle executable=%d\n", ready);
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		if (!device || ![device isKindOfClass:NSClassFromString(@"PoplarMetalDevice")]) {
			fprintf(stderr, "STAGE10B.2: discovery failed class=%s\n",
			    device ? NSStringFromClass([device class]).UTF8String : "nil");
			return 1;
		}
		id<MTLCommandQueue> queue = [device newCommandQueue];
		id<MTLBuffer> buffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
		BOOL ok = ready && queue && buffer && buffer.contents && buffer.length >= 4096;
		fprintf(stderr, "STAGE10B.2: discovery %s queue=%d shared=%d\n",
		    device.name.UTF8String, queue != nil, ok);
		[buffer release];
		[queue release];
		[device release];
		return ok ? 0 : 1;
	}
}
