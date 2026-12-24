/* SPDX-License-Identifier: MIT
 * What ir3 takes from POSIX and Windows lacks. The checker reaches neither function: one reads
 * replacement shaders, the other keeps a disassembly (air_sweep -d prints it directly). */
#pragma once
#include <pthread.h>
#include <stdio.h>

static inline FILE *
open_memstream(char **data, size_t *size)
{
   *data = NULL;
   *size = 0;
   return tmpfile();
}

static inline int
getline(char **line, size_t *size, FILE *file)
{
   return -1;
}
