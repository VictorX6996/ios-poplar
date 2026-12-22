#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "air_module.h"
#include "util/ralloc.h"
#include "util/u_printf.h"

/* The standalone reader does not link Mesa's GPU printf runtime. */
size_t
u_printf_length(const char *fmt, va_list args)
{
   va_list copy;
   va_copy(copy, args);
   int size = vsnprintf(NULL, 0, fmt, copy);
   va_end(copy);
   return size < 0 ? 0 : (size_t)size;
}

int
main(void)
{
   static const struct {
      const char *entry;
      const char *stage;
   } fixtures[] = {
      { "tri_flat_fs", "air.fragment" },
      { "tri_flat_vs", "air.vertex" },
      { "fill_id", "air.kernel" },
   };
   int failed = 0;
   for (unsigned i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
      char path[128];
      snprintf(path, sizeof(path), "%s.bc", fixtures[i].entry);
      FILE *file = fopen(path, "rb");
      if (!file) {
         perror(path);
         failed = 1;
         continue;
      }
      unsigned char data[16384];
      size_t size = fread(data, 1, sizeof(data), file);
      bool complete = feof(file) && !ferror(file);
      fclose(file);

      void *ctx = ralloc_context(NULL);
      const char *error = NULL;
      struct air_module *module = complete ? air_module_read(ctx, data, size, &error) : NULL;
      bool stage_found = false;
      if (module) {
         for (unsigned j = 0; j < module->num_named_md; j++)
            stage_found |= !strcmp(module->named_md[j].name, fixtures[i].stage);
      }
      if (!module || !air_module_find_function(module, fixtures[i].entry) || !stage_found) {
         fprintf(stderr, "%s: %s\n", path, error ? error : "missing entry or stage, or incomplete read");
         failed = 1;
      } else {
         printf("%s: parsed %s (%s)\n", path, fixtures[i].entry, fixtures[i].stage);
      }
      ralloc_free(ctx);
   }
   return failed;
}
