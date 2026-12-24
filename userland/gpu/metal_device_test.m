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
    "fragment out read_fs(float mask [[color(1)]]) { return { float4(mask, 0.0, 0.0, 1.0), 0.0 }; }\n"
    /* buffer_image_blit in small: quads from a device buffer, pixels from a device byte buffer */
    "struct rect { float x0, y0, x1, y1; };\n"
    "vertex float4 rect_vs(ushort i [[vertex_id]], ushort n [[instance_id]],\n"
    "    const device rect *r [[buffer(1)]]) {\n"
    "	return float4(i & 1 ? r[n].x1 : r[n].x0, i & 2 ? r[n].y1 : r[n].y0, 0.0, 1.0); }\n"
    "fragment out byte_fs(float4 p [[position]], const device uchar *b [[buffer(0)]]) {\n"
    "	return { float4(float(b[uint(p.y) * 64 + uint(p.x)]) / 255.0, 0.0, 0.0, 1.0), 0.0 }; }\n";

static id<MTLRenderPipelineState>
fetch_pipeline(id<MTLDevice> device, id<MTLLibrary> library, NSString *vertex, NSString *fragment, BOOL add)
{
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor new] autorelease];
	NSError *error = nil;

	d.vertexFunction = [[library newFunctionWithName:vertex] autorelease];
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
	id<MTLRenderPipelineState> add = fetch_pipeline(device, library, @"fetch_vs", @"add_fs", YES);
	id<MTLRenderPipelineState> read = fetch_pipeline(device, library, @"fetch_vs", @"read_fs", NO);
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

	/* Two instances from base instance 1, bound 16 bytes in: the upper half, then the lower. */
	static const float rects[][4] = { { 9, 9, 9, 9 }, { 9, 9, 9, 9 }, { -1, 0, 1, 1 }, { -1, -1, 1, 0 } };
	uint8_t bytes[SIDE * SIDE];
	for (int i = 0; i < SIDE * SIDE; i++)
		bytes[i] = i * 7 + i / SIDE;
	id<MTLRenderPipelineState> blit = fetch_pipeline(device, library, @"rect_vs", @"byte_fs", NO);
	id<MTLBuffer> quads = [[device newBufferWithBytes:rects length:sizeof(rects) options:0] autorelease];
	id<MTLBuffer> image = [[device newBufferWithBytes:bytes length:sizeof(bytes) options:0] autorelease];
	if (!blit || !quads || !image)
		return 1;
	commands = [queue commandBuffer];
	encoder = [commands renderCommandEncoderWithDescriptor:pass];
	[encoder setRenderPipelineState:blit];
	[encoder setVertexBuffer:quads offset:16 atIndex:1];
	[encoder setFragmentBuffer:image offset:0 atIndex:0];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:2 baseInstance:1];
	[encoder endEncoding];
	[commands commit];
	[commands waitUntilCompleted];

	unsigned missing = 0;
	wrong = 0;
	[color getBytes:pixels bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
	for (int i = 0; i < SIDE * SIDE; i++) {
		missing += pixels[i * 4 + 3] != 255;
		wrong += abs(pixels[i * 4] - bytes[i]) > 1;
	}
	BOOL drawn = commands.status == MTLCommandBufferStatusCompleted && wrong == 0 && missing == 0;
	fprintf(stderr, "STAGE10B.7: device buffers %s status=%lu undrawn=%u wrong=%u first=%u,%u,%u,%u (want %u,%u,%u,%u)\n",
	    drawn ? "PASS" : "FAIL", (unsigned long)commands.status, missing, wrong, pixels[0], pixels[4],
	    pixels[8], pixels[12], bytes[0], bytes[1], bytes[2], bytes[3]);
	return !(ok && drawn);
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
