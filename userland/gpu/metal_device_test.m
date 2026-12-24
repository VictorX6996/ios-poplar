#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>

int metal_device_test(void);

/*
 * CoreAnimation's path renderer in small: two draws add 0.25 each into an R32Float mask,
 * then a third reads the mask back with [[color(1)]] and writes it as red. The left half is
 * outside the scissor of the two, so red must be 0 there and 0.5 (128) on the right.
 */
static NSString *const fetch_source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct out { float4 color [[color(0)]]; float mask [[color(1)]]; };\n"
    "vertex float4 fetch_vs(uint i [[vertex_id]]) {\n"
    "	return float4(float2((i << 1) & 2, i & 2) * 2.0 - 1.0, 0.0, 1.0); }\n"
    "fragment out add_fs() { return { float4(0.0), 0.25 }; }\n"
    "fragment out read_fs(float mask [[color(1)]]) { return { float4(mask, 0.0, 0.0, 1.0), 0.0 }; }\n";

static id<MTLRenderPipelineState>
fetch_pipeline(id<MTLDevice> device, id<MTLLibrary> library, NSString *fragment, BOOL add)
{
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor new] autorelease];
	NSError *error = nil;

	d.vertexFunction = [[library newFunctionWithName:@"fetch_vs"] autorelease];
	d.fragmentFunction = [[library newFunctionWithName:fragment] autorelease];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	d.colorAttachments[0].writeMask = add ? MTLColorWriteMaskNone : MTLColorWriteMaskAll;
	d.colorAttachments[1].pixelFormat = MTLPixelFormatR32Float;
	d.colorAttachments[1].blendingEnabled = add;
	d.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOne;
	d.colorAttachments[1].destinationRGBBlendFactor = add ? MTLBlendFactorOne : MTLBlendFactorZero;
	id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
	if (!state)
		fprintf(stderr, "STAGE10B.6: fetch pipeline %s failed: %s\n", fragment.UTF8String,
		    error.localizedDescription.UTF8String);
	return [state autorelease];
}

static int
fetch_test(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	enum { SIDE = 64 };
	__block id<MTLLibrary> library = nil;
	dispatch_semaphore_t compiled = dispatch_semaphore_create(0);

	[device newLibraryWithSource:fetch_source options:nil
	    completionHandler:^(id<MTLLibrary> made, NSError *error) {
		library = [made retain];
		if (!made)
			fprintf(stderr, "STAGE10B.6: fetch source failed: %s\n",
			    error.localizedDescription.UTF8String);
		dispatch_semaphore_signal(compiled);
	}];
	if (dispatch_semaphore_wait(compiled, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) || !library) {
		fprintf(stderr, "STAGE10B.6: fetch test inconclusive, no shader library\n");
		return 1;
	}
	id<MTLRenderPipelineState> add = fetch_pipeline(device, library, @"add_fs", YES);
	id<MTLRenderPipelineState> read = fetch_pipeline(device, library, @"read_fs", NO);
	if (!add || !read)
		return 1;

	MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
	    width:SIDE height:SIDE mipmapped:NO];
	t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	t.storageMode = MTLStorageModeShared;
	id<MTLTexture> color = [[device newTextureWithDescriptor:t] autorelease];
	t.pixelFormat = MTLPixelFormatR32Float;
	id<MTLTexture> mask = [[device newTextureWithDescriptor:t] autorelease];
	if (!color || !mask) {
		fprintf(stderr, "STAGE10B.6: fetch textures failed\n");
		return 1;
	}

	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	pass.colorAttachments[0].texture = color;
	pass.colorAttachments[1].texture = mask;
	for (int i = 0; i < 2; i++) {
		pass.colorAttachments[i].loadAction = MTLLoadActionClear;
		pass.colorAttachments[i].storeAction = MTLStoreActionStore;
	}
	id<MTLCommandBuffer> commands = [queue commandBuffer];
	id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
	[encoder setRenderPipelineState:add];
	[encoder setScissorRect:(MTLScissorRect){ SIDE / 2, 0, SIDE / 2, SIDE }];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[encoder setRenderPipelineState:read];
	[encoder setScissorRect:(MTLScissorRect){ 0, 0, SIDE, SIDE }];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[encoder endEncoding];
	[commands commit];
	[commands waitUntilCompleted];

	static uint8_t pixels[SIDE * SIDE * 4];
	unsigned wrong = 0;
	[color getBytes:pixels bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
	for (int i = 0; i < SIDE * SIDE; i++) {
		int want = i % SIDE < SIDE / 2 ? 0 : 128;
		wrong += abs(pixels[i * 4] - want) > 1 || pixels[i * 4 + 3] != 255;
	}
	const uint8_t *left = &pixels[(SIDE / 2 * SIDE + SIDE / 4) * 4], *right = left + SIDE * 2;
	BOOL ok = commands.status == MTLCommandBufferStatusCompleted && wrong == 0;
	fprintf(stderr, "STAGE10B.6: framebuffer fetch %s status=%lu wrong=%u left=%u,%u right=%u,%u (want 0,255 128,255)\n",
	    ok ? "PASS" : "FAIL", (unsigned long)commands.status, wrong, left[0], left[3], right[0], right[3]);
	return !ok;
}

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
		if (ok)
			ok = fetch_test(device, queue) == 0;
		[buffer release];
		[queue release];
		[device release];
		return ok ? 0 : 1;
	}
}
