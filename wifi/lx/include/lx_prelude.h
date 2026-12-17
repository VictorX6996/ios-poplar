/*
 * Included before every file of the driver. FreeBSD's 802.11 headers define the access categories
 * (WME_AC_BE ...) as macros and ath11k's core.h declares them as an enumeration with the same values:
 * the headers are read first, here, and the macros dropped, so the driver's own declaration stands.
 */
/*
 * Apple Clang 16 knows __counted_by but cannot take typeof() of a flexible array that has one
 * (kzalloc_flex() in ce.c): LinuxKPI's compiler.h is read first, here, and the attribute dropped.
 */
#include <linux/compiler.h>
#undef __counted_by
#define __counted_by(_x)
#undef __counted_by_le
#define __counted_by_le(_x)
#undef __counted_by_be
#define __counted_by_be(_x)
#include <net/mac80211.h>
#undef WME_AC_BE
#undef WME_AC_BK
#undef WME_AC_VI
#undef WME_AC_VO
#undef WME_NUM_AC
#include <lx_more.h>
