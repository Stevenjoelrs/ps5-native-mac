#include <stdint.h>
#include "ldr/module_abi.h"

static uint64_t bias_slot;
static const ldr_runtime* runtime_slot;
static const uint8_t image[8] = {0};
static const ldr_segment segments[] = {
    {0, sizeof(image), sizeof(image), LDR_SEG_R, 0, image},
};
static const ldr_symbol null_symbol[] = {
    {"", 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX},
};

#if defined(DRY_TLS)
static const ldr_import imports[] = {
    {"TLS_MISSING_NID", "libLdrMissing", "libLdrMissing", "dry_tls_missing", 6, LDR_IMPORT_MISSING, 0},
};
static const ldr_symbol tls_symbols[] = {
    {"", 0, 0, 0, 0, 0, UINT32_MAX, UINT32_MAX},
    {"TLS_MISSING_NID", 0, 0, 6, 1, 0, 0, UINT32_MAX},
};
static const ldr_rela tls_relas[] = {
    {8, (((uint64_t)1) << 32) | 16, 0}, /* R_X86_64_DTPMOD64 */
    {16, (((uint64_t)1) << 32) | 17, 0}, /* R_X86_64_DTPOFF64 */
    {24, (((uint64_t)1) << 32) | 18, 0}, /* R_X86_64_TPOFF64 */
};
#define DRY_FILE "dry-tls.prx"
#define DRY_NAME "dry-tls"
#define DRY_IMPORTS imports
#define DRY_IMPORT_COUNT 1
#define DRY_SYMBOLS tls_symbols
#define DRY_SYMBOL_COUNT 2
#define DRY_RELA 3
#define DRY_RELAS tls_relas
#else
static const ldr_rela relas[] = {
    {0x5000, 8, 0}, /* R_X86_64_RELATIVE outside the 16 KiB page-rounded image */
};
#define DRY_FILE "dry-reloc.prx"
#define DRY_NAME "dry-reloc"
#define DRY_IMPORTS 0
#define DRY_IMPORT_COUNT 0
#define DRY_RELA 1
#define DRY_RELAS relas
#define DRY_SYMBOLS null_symbol
#define DRY_SYMBOL_COUNT 1
#endif

__attribute__((visibility("default")))
const ldr_module_desc ldr_module_descriptor = {
    .abi_version = LDR_MODULE_ABI_VERSION,
    .ctx_size = 0xA8,
    .name = DRY_NAME,
    .file_name = DRY_FILE,
    .is_executable = 0,
    .elf_type = 3,
    .image_low = 0,
    .image_high = sizeof(image),
    .image_align = 0x1000,
    .segments = segments,
    .segment_count = 1,
    .rela_count = DRY_RELA,
    .relas = DRY_RELAS,
    .symbols = DRY_SYMBOLS,
    .symbol_count = DRY_SYMBOL_COUNT,
    .imports = DRY_IMPORTS,
    .import_count = DRY_IMPORT_COUNT,
    .bias_slot = &bias_slot,
    .runtime_slot = &runtime_slot,
#if defined(DRY_TLS)
    .tls = {1, 0, 8, 16, 8}, /* real PT_TLS metadata for the three TLS relocation forms */
#endif
    .build_id = "synthetic-dry-contract",
};
