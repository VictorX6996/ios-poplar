#include <stddef.h>
#include <stdio.h>

extern int OSMesaPoplarAIRTest(int argc, char **argv);

__attribute__((visibility("default")))
int PoplarMetalProbe(void);

int
PoplarMetalProbe(void)
{
	char *args[] = { "PoplarMetal", "/poplar/lib/air/tri_flat_fs.bc", NULL };
	int status = OSMesaPoplarAIRTest(2, args);
	fprintf(stderr, "STAGE10B: PoplarMetal.bundle FD540 render status=%d\n", status);
	return status;
}
