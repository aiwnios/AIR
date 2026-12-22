/* Native AOT leaf inlining, shared by the direct handoff and AIR. */
#pragma once
#include <stdint.h>
#include <stddef.h>
struct CCmpCtrl;
enum { AIWN_HCRT_VM_SLOT = 1024, AIWN_HCRT_STOCK_SLOT = 1536 };

void AiwnSetBootstrapCompiler(int (*read_only_import)(const char *name));
int AiwnIsBootstrapBuild(void);
int AiwnBootstrapReadOnlyImport(const char *name);
int AiwnAotInlineEnabled(void);
int AiwnAotInlineRequested(void);
int AiwnHcrtAirbcSave(void);
int AiwnHcrtVmRequested(void);
enum { AIWN_HCRT_STOCK_LEGACY=1, AIWN_HCRT_STOCK_INDEXED, AIWN_HCRT_STOCK_MERGED };
int AiwnHcrtStockRequested(void); /* zero, or one of the stock link modes above */
int AiwnHcrtNativeReadsRequested(void);
int64_t AiwnHcrtStockReadHeap(int64_t *args);
int64_t AiwnHcrtStockNext(int64_t *args);
int AiwnHcrtVmUnitsRequested(void);
int64_t AiwnHcrtVmUnit(int64_t *args);
int64_t AiwnHcrtVmLinkNext(int64_t *args);
int64_t AiwnAotInlineScope(int64_t *args);
enum { AIWN_JIT_INLINE_CALLER_VALUES = 2048 };
int AiwnJitInlineEnabled(void);
void AiwnJitInlineSaveHcrt(const char *drive);
void AiwnJitInlineBindHcrt(const void *image, size_t size, const void *base,
                          size_t code_size);
char *AiwnLoadHcrt(char *image, int64_t size);
