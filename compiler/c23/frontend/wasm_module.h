/* Wasm module assembly for the C23 frontend's Wasm64 output path.
 *
 * AIR's Wasm backend emits one function body per AirFunction. This module
 * collects those bodies and writes one self-contained Wasm64 module: five
 * reserved functions (3 = the in-module frame allocator), the C functions at
 * index 5 + symbol id (plus one WASI import when enabled), a memory/global
 * for the guest heap and frame stack, a data segment, an optional
 * function-pointer table, and a type section shared with the emitter. */
#ifndef AIR_C23_WASM_MODULE_H
#define AIR_C23_WASM_MODULE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "air/air.h"

typedef struct AirWasmFunction {
  char *name;
  uint32_t sym_id;
  unsigned type_index; /* index in the module type list */
  uint8_t *code;
  size_t size;
  int exported; /* C external linkage: export from the linked module */
  AirReloc *relocs; /* object mode: index relocations within code */
  unsigned nrelocs;
} AirWasmFunction;

typedef struct {
  unsigned nparams;
  AirType params[16];
  unsigned nresults;
  AirType ret;
} AirWasmModuleType;

typedef struct {
  char *name;   /* import field name, e.g. "helper" */
  char *module; /* import module, e.g. "env" */
  unsigned type_index;
} AirWasmImport;

typedef struct {
  char *name;
  unsigned offset, size; /* within the single data segment */
  int defined;           /* 0: external symbol resolved by the linker */
} AirWasmDataSymbol;

typedef struct {
  unsigned offset; /* within the single data segment */
  unsigned target; /* data symbol index */
  int addend;
  unsigned width;  /* 4 or 8 */
} AirWasmDataReloc;

typedef struct AirWasmModule {
  AirWasmFunction *funcs;
  size_t nfuncs, capfuncs;
  /* Direct-call targets, for a diagnostic when one has no definition. */
  uint32_t *targets;
  char **target_names;
  size_t ntargets, captargets, captargetnames;
  AirWasmModuleType *types;
  size_t ntypes, captypes;
  AirWasmImport *imports;
  size_t nimports, capimports;
  AirWasmDataSymbol *data_symbols;
  size_t ndata_symbols, capdata_symbols;
  AirWasmDataReloc *data_relocs;
  size_t ndata_relocs, capdata_relocs;
  unsigned *table_funcs; /* function indices listed in the element segment */
  size_t ntable_funcs, captable_funcs;
  int memory64;
  /* Static data image placed at data_base in linear memory. */
  uint8_t *data;
  size_t data_size;
  uint64_t data_base;
  int wasi; /* add a WASI proc_exit import and a _start export */
  int table; /* a function address was taken or an indirect call exists */
  int need_frame; /* some body calls the frame allocator (index 3) */
  char error[256];
} AirWasmModule;

void air_wasm_module_init(AirWasmModule *m, int memory64);
void air_wasm_module_free(AirWasmModule *m);

/* First C function index; the five reserved functions occupy 0..4. */
enum { AIR_WASM_GUEST_BASE_INDEX = 5 };
/* Guest address used to route a direct call through AIR's bundle emitter.
 * The emitter turns `imm - guest_base` into a Wasm function index. */
enum { AIR_WASM_GUEST_ADDR_BASE = 1048576 };
/* Function-pointer values are table indices at this base. */
enum { AIR_WASM_TABLE_BASE = 1 };

/* Module type list shared with the AIR Wasm emitter. Index 0 is the first
 * entry; the reserved trap/frame/WASI types are appended when needed. */
int air_wasm_module_set_types(AirWasmModule *m, const AirWasmCallSig *types,
                              unsigned ntypes);
unsigned air_wasm_module_type_index(const AirWasmModule *m, unsigned nparams,
                                    const AirType *params, AirType ret);

int air_wasm_module_add_function(AirWasmModule *m, const char *name,
                                 uint32_t sym_id, unsigned type_index,
                                 int exported, const uint8_t *code, size_t size,
                                 const AirReloc *relocs, unsigned nrelocs);
int air_wasm_module_note_target(AirWasmModule *m, uint32_t sym_id, const char *name);

/* Undefined function import; returns its function-import index. */
unsigned air_wasm_module_add_import(AirWasmModule *m, const char *module,
                                    const char *name, unsigned type_index);
void air_wasm_module_need_frame(AirWasmModule *m);
/* Returns the data-symbol index + 1, or 0 on failure. */
int air_wasm_module_add_data_symbol(AirWasmModule *m, const char *name,
                                   unsigned offset, unsigned size, int defined);
int air_wasm_module_add_data_reloc(AirWasmModule *m, unsigned offset,
                                  unsigned target, int addend, unsigned width);
int air_wasm_module_add_table_func(AirWasmModule *m, unsigned func_index);

/* Copies the static data image. The frame region starts above it. */
int air_wasm_module_set_data(AirWasmModule *m, uint64_t base,
                             const uint8_t *bytes, size_t size);

/* Emit a WASI command module: imports wasi_snapshot_preview1.proc_exit and
 * exports _start, which calls main and exits with its result. */
void air_wasm_module_enable_wasi(AirWasmModule *m);

/* Emit the function-pointer table/element segment. */
void air_wasm_module_need_table(AirWasmModule *m);

/* Writes the module. Returns NULL on success, or a static error message. */
const char *air_wasm_module_finish(AirWasmModule *m, FILE *out);

/* Writes a relocatable Wasm object (linking section + reloc.CODE) that
 * wasm-ld can link. Requires object-mode relocations from the AIR emitter. */
const char *air_wasm_module_finish_object(AirWasmModule *m, FILE *out);

#endif
