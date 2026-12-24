/* SPDX-License-Identifier: MIT
 * Compile every function of a .metallib for the Adreno 540, with no phone.
 *
 * This is the phone's own path: air_metal.c is included whole, softpipe gives it buffers and
 * state objects, and the screen answers as FD540 with ir3 behind its shader hooks. Output is one
 * B line before each function and one R line after it, so a crash names its function.
 *
 *   air_sweep [-f FIRST] [-n NAME] [-c 0|1|u] [-d] FILE
 *   air_sweep -t       rwa_half_test on softpipe: whether the test itself is right
 *
 * -c: function constants all 0 (default), all 1, or not given. -d: print the ir3 disassembly.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#undef near
#undef far
#endif

#include "util/blob.h"
#include "util/mesa-blake3.h"
#include "util/simple_mtx.h"
#include "nir_serialize.h"
/* (surfaces of other processes: compiled, never called here) */
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wint-conversion"
#include "compiler/air/air_metal.c"
#pragma GCC diagnostic pop

#include "freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"

static struct ir3_compiler *sweep_compiler;
static bool sweep_disasm;

/* what the last stage handed to ir3 became */
static struct {
   bool ran, failed;
   unsigned ubos, ssbos, images, textures;
   unsigned instrs, dwords, full, half, constlen, pvtmem, samplers, loops, stp;
   unsigned binning_instrs;
} result;

static struct ir3_shader_variant *
sweep_variant(struct ir3_shader *shader, struct ir3_shader_key key, bool binning)
{
   ir3_key_clear_unused(&key, shader);
   return ir3_shader_get_variant(shader, &key, binning, false, NULL, NULL);
}

/* ir3_shader_state_create, create_initial_variants and the compute pair, less the uploads */
static void *
sweep_compile(nir_shader *nir, unsigned shared)
{
   const struct ir3_shader_options options = {
      .api_wavesize = IR3_SINGLE_OR_DOUBLE,
      .real_wavesize = IR3_SINGLE_OR_DOUBLE,
   };
   mesa_shader_stage stage = nir->info.stage;
   struct ir3_shader_key key = { 0 };
   if (stage != MESA_SHADER_COMPUTE) {
      key.ucp_enables = MASK(nir->info.clip_distance_array_size);
      key.msaa = true;
   }
   memset(&result, 0, sizeof(result));
   result.ran = true;
   result.ubos = nir->info.num_ubos;
   result.ssbos = nir->info.num_ssbos;
   result.images = nir->info.num_images;
   result.textures = BITSET_LAST_BIT(nir->info.textures_used);

   struct ir3_shader *shader = ir3_shader_from_nir(sweep_compiler, nir, &options);
   if (stage == MESA_SHADER_COMPUTE)
      shader->cs.req_local_mem = shared;
   struct ir3_shader_variant *v = sweep_variant(shader, key, false);
   if (v && stage != MESA_SHADER_COMPUTE && v->constlen > sweep_compiler->max_const_safe) {
      key.safe_constlen = true;
      v = sweep_variant(shader, key, false);
      key.safe_constlen = false;
   }
   if (!v) {
      result.failed = true;
      return shader;
   }
   result.instrs = v->info.instrs_count;
   result.dwords = v->info.sizedwords;
   result.full = v->info.max_reg + 1;
   result.half = v->info.max_half_reg + 1;
   result.constlen = v->constlen;
   result.pvtmem = v->pvtmem_size;
   result.samplers = v->num_samp;
   result.loops = v->loops;
   result.stp = v->info.stp_count + v->info.ldp_count;
   if (sweep_disasm)
      ir3_shader_disasm(v, v->bin, stdout);
   if (stage == MESA_SHADER_VERTEX) {
      v = sweep_variant(shader, key, true);
      if (v)
         result.binning_instrs = v->info.instrs_count;
      else
         result.failed = true;
   }
   return shader;
}

static void *
sweep_create_stage(struct pipe_context *pipe, const struct pipe_shader_state *cso)
{
   return sweep_compile(cso->ir.nir, 0);
}

static void *
sweep_create_compute(struct pipe_context *pipe, const struct pipe_compute_state *cso)
{
   return sweep_compile((nir_shader *)cso->prog, cso->static_shared_mem);
}

static void
sweep_delete(struct pipe_context *pipe, void *cso)
{
   ir3_shader_destroy(cso);
}

static const char *
sweep_name(struct pipe_screen *screen)
{
   return "FD540";
}

static bool
sweep_open(struct rwa_device *device)
{
   static struct fd_dev_info info;
   static const struct fd_dev_id id = { .gpu_id = 540 };
   if (!fd_dev_info_raw(&id))
      return false;
   info = fd_dev_info(&id);
   /* as ir3_screen_init fills them for gen 5 */
   const struct ir3_compiler_options options = {
      .bindless_fb_read_descriptor = -1,
      .bindless_fb_read_slot = -1,
   };
   sweep_compiler = ir3_compiler_create(NULL, &id, &info, &options);

   glsl_type_singleton_init_or_ref();
   struct pipe_screen *screen = softpipe_create_screen(null_sw_create());
   struct pipe_context *pipe = screen ? screen->context_create(screen, NULL, 0) : NULL;
   if (!sweep_compiler || !pipe)
      return false;
   screen->get_name = sweep_name;
   screen->finalize_nir = NULL;
   ((struct pipe_caps *)&screen->caps)->fs_position_is_sysval = true;
   pipe->create_vs_state = sweep_create_stage;
   pipe->create_fs_state = sweep_create_stage;
   pipe->create_compute_state = sweep_create_compute;
   pipe->delete_vs_state = pipe->delete_fs_state = pipe->delete_compute_state = sweep_delete;
   pipe->get_compute_state_info = NULL;

   device->screen = screen;
   device->pipe = pipe;
   device->nir_options = ir3_get_compiler_options(sweep_compiler);
   device->max_threads_per_group = 1024;
   device->thread_execution_width = 32;
   device->ubo_offset_align = 64;
   device->ssbo_offset_align = 64;
   return true;
}

static bool
sweep_render_stage(struct rwa_device *device, const struct air_metallib_function *f,
                   char *why, size_t why_size)
{
   void *mem = ralloc_context(NULL);
   struct air_constant_value *constants;
   unsigned count = module_constants(mem, f->bitcode, f->bitcode_size, &constants);
   struct air_linked_function *linked;
   unsigned num_linked = module_linked(mem, f->bitcode, &linked);
   const struct air_to_nir_options options = {
      .constants = constants, .num_constants = count,
      .linked = linked, .num_linked = num_linked, .sample_count = 1,
   };
   struct air_shader_info info = { 0 };
   const char *error = NULL;
   nir_shader *nir = air_to_nir(mem, f->bitcode, f->bitcode_size, f->name, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "not translated");
      ralloc_free(mem);
      return false;
   }
   pack_lone_varyings(nir, info.stage == MESA_SHADER_VERTEX ? nir_var_shader_out : nir_var_shader_in);
   void *cso = make_stage_cso(device, nir, NULL, why, why_size);
   ralloc_free(mem);
   return cso != NULL;
}

static bool
sweep_kernel(struct rwa_device *device, const struct air_metallib_function *f,
             char *why, size_t why_size)
{
   static const unsigned block[3] = { 8, 8, 1 };
   struct rwa_compute_info info;
   struct rwa_compute *compute = rwa_compute_create(device, f->bitcode, f->bitcode_size, f->name,
                                                    &info, why, why_size);
   return compute && compute_state_for(compute, block, -1, why, why_size);
}

static void
sweep_constants(const struct air_metallib_function *f, char mode)
{
   if (mode == '0')
      return;
   void *mem = ralloc_context(NULL);
   struct air_constant_value *declared;
   unsigned count = air_module_function_constants(mem, f->bitcode, f->bitcode_size, &declared);
   struct rwa_constant *values = rzalloc_array(mem, struct rwa_constant, MAX2(count, 1));
   for (unsigned i = 0; i < count; i++) {
      values[i].index = declared[i].index;
      values[i].size = 1;
      values[i].bytes[0] = 1;
   }
   rwa_constants_register(f->bitcode, f->bitcode_size, values, mode == '1' ? count : 0);
   ralloc_free(mem);
}

static void
sweep_one(struct rwa_device *device, unsigned index, const struct air_metallib_function *f, char mode)
{
   char why[1024] = "";
   void *mem = ralloc_context(NULL);
   const char *calls = NULL, *error = NULL;

   printf("B\t%u\t%s\t%s\n", index, air_metallib_type_name(f->type), f->name);
   fflush(stdout);
   memset(&result, 0, sizeof(result));
   int stage = air_module_stage(mem, f->bitcode, f->bitcode_size, &calls, &error);
   if (stage == MESA_SHADER_NONE) {
      /* linked into a pipeline by its caller; nothing to compile alone */
      printf("R\t%u\tlibrary\n", index);
   } else {
      struct timespec a, b;
      sweep_constants(f, mode);
      clock_gettime(CLOCK_MONOTONIC, &a);
      bool made = stage == MESA_SHADER_COMPUTE ? sweep_kernel(device, f, why, sizeof(why))
                                               : sweep_render_stage(device, f, why, sizeof(why));
      clock_gettime(CLOCK_MONOTONIC, &b);
      const char *status = "ok";
      if (!made && !result.ran)
         status = "translate";
      else if (!made || result.failed)
         status = "ir3";
      else if (result.ubos > PIPE_MAX_CONSTANT_BUFFERS || result.textures > RWA_MAX_TEXTURES ||
               result.samplers > RWA_MAX_TEXTURES)
         status = "limit";
      for (char *p = why; *p; p++)
         if (*p == '\n' || *p == '\t')
            *p = ' ';
      printf("R\t%u\t%s\tms=%.0f instrs=%u bin=%u dwords=%u full=%u half=%u const=%u pvtmem=%u "
             "stp=%u loops=%u ubos=%u ssbos=%u images=%u tex=%u samp=%u\t%s\n", index, status,
             (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6, result.instrs,
             result.binning_instrs, result.dwords, result.full, result.half, result.constlen,
             result.pvtmem, result.stp, result.loops, result.ubos, result.ssbos, result.images,
             result.textures, result.samplers, why);
   }
   fflush(stdout);
   ralloc_free(mem);
}

static int
sweep_test(void)
{
   static struct rwa_device device;
   static char out[8192];
   glsl_type_singleton_init_or_ref();
   struct pipe_screen *screen = softpipe_create_screen(null_sw_create());
   device.screen = screen;
   device.pipe = screen ? screen->context_create(screen, NULL, 0) : NULL;
   if (!device.pipe)
      return 2;
   device.software = true;
   device.nir_options = screen->nir_options[MESA_SHADER_COMPUTE];
   device.max_threads_per_group = 1024;
   device.thread_execution_width = 1;
   device.ubo_offset_align = device.ssbo_offset_align = 64;
   int rc = rwa_half_test(&device, out, sizeof(out));
   printf("%s\nrc=%d bytes=%zu\n", out, rc, strlen(out));
   return rc != 0;
}

int
main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "-t"))
      return sweep_test();
   unsigned first = 0;
   const char *only = NULL, *path = NULL;
   char mode = '0';
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "-f") && i + 1 < argc)
         first = strtoul(argv[++i], NULL, 0);
      else if (!strcmp(argv[i], "-n") && i + 1 < argc)
         only = argv[++i];
      else if (!strcmp(argv[i], "-c") && i + 1 < argc)
         mode = argv[++i][0];
      else if (!strcmp(argv[i], "-d"))
         sweep_disasm = true;
      else
         path = argv[i];
   }
   if (!path) {
      fprintf(stderr, "usage: air_sweep [-f FIRST] [-n NAME] [-c 0|1|u] [-d] FILE\n");
      return 2;
   }
#ifdef _WIN32
   SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif

   FILE *file = fopen(path, "rb");
   if (!file) {
      perror(path);
      return 2;
   }
   fseek(file, 0, SEEK_END);
   long size = ftell(file);
   fseek(file, 0, SEEK_SET);
   void *data = malloc(size);
   if (!data || fread(data, 1, size, file) != (size_t)size) {
      fprintf(stderr, "%s: not read\n", path);
      return 2;
   }
   fclose(file);

   struct air_metallib lib;
   const char *error = NULL;
   if (!air_metallib_parse(NULL, data, size, &lib, &error)) {
      fprintf(stderr, "%s: %s\n", path, error ? error : "not a metallib");
      return 2;
   }
   static struct rwa_device device;
   if (!sweep_open(&device)) {
      fprintf(stderr, "no FD540 compiler\n");
      return 2;
   }
   printf("N\t%u\n", lib.num_functions);
   for (unsigned i = first; i < lib.num_functions; i++)
      if (!only || !strcmp(only, lib.functions[i].name))
         sweep_one(&device, i, &lib.functions[i], mode);
   printf("E\n");
   return 0;
}
