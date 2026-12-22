/* Decode the real SQLite sidecar with AIR's production reflection consumer.
 * Do not duplicate assumptions about serialized version or record sizes. */
#include "air/reflect.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  FILE *file = fopen(argv[1], "rb");
  if (!file) {
    perror(argv[1]);
    return 1;
  }
  long length = -1;
  if (fseek(file, 0, SEEK_END) == 0) length = ftell(file);
  if (length <= 0 || fseek(file, 0, SEEK_SET) != 0) {
    fprintf(stderr, "missing or empty SQLite reflection artifact\n");
    fclose(file);
    return 1;
  }

  size_t size = (size_t)length;
  uint8_t *bytes = malloc(size);
  int read_ok = bytes && fread(bytes, 1, size, file) == size;
  if (fclose(file) != 0) read_ok = 0;
  AirReflectRegistry registry = {0};
  int decoded = read_ok && air_reflect_decode_section(&registry, bytes, size);
  free(bytes);
  /* The consumer checks the magic, version, truncation and exact record
   * consumption. Also reject an empty or unrelated but well-formed sidecar. */
  const AirReflectFunc *open_func = decoded ? air_reflect_find_func(&registry, "sqlite3_open") : NULL;
  const AirReflectFunc *step_func = decoded ? air_reflect_find_func(&registry, "sqlite3_step") : NULL;
  int valid = decoded && registry.type_count && registry.func_count &&
              registry.str_len && open_func && open_func->param_count == 2 &&
              step_func && step_func->param_count == 1;
  if (valid)
    printf("SQLite reflection artifact: %zu bytes; %zu types, %zu functions (ARRF v%u)\n",
           size, registry.type_count, registry.func_count, AIR_REFLECT_FORMAT_VERSION);
  else
    fprintf(stderr, "AIRcc produced an invalid or empty ARRF v%u SQLite reflection registry\n",
            AIR_REFLECT_FORMAT_VERSION);
  air_reflect_free(&registry);
  return valid ? 0 : 1;
}
