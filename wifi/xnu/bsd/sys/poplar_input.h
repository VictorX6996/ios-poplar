#ifndef _SYS_POPLAR_INPUT_H_
#define _SYS_POPLAR_INPUT_H_
#include <stdbool.h>
#include <sys/cdefs.h>
#include <sys/systm.h>
__BEGIN_DECLS
bool hakios_wifi_verbose(void);
__END_DECLS
#define hakios_wifi_tell(...) printf(__VA_ARGS__)
#define hakios_wifi_say(...)  do { if (hakios_wifi_verbose()) printf(__VA_ARGS__); } while (0)
#endif
