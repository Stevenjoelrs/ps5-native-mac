/* Synthetic executable descriptor: loading is safe, but either guest entry point
 * would write the test marker and abort. There are deliberately no host constructors. */
#include <stdio.h>
#include <stdlib.h>
#include "ldr/module_abi.h"

static uint64_t bias_slot;
static const ldr_runtime* runtime_slot;
static const uint8_t image[64] = {0};
static const ldr_segment segments[] = {
    {0, sizeof(image), sizeof(image), LDR_SEG_R | LDR_SEG_X, 0, image},
};

static void unexpected_execution(void* ctx) {
    (void)ctx;
    const char* marker = getenv("LDR_DRY_RUN_MARKER");
    if (marker) {
        FILE* file = fopen(marker, "w");
        if (file) {
            fputs("guest executable entry/init ran\n", file);
            fclose(file);
        }
    }
    abort();
}

static const ldr_fn_entry functions[] = {
    {0x10, unexpected_execution, "dry_exec_entry"},
    {0x20, unexpected_execution, "dry_exec_init"},
};

__attribute__((visibility("default")))
const ldr_module_desc ldr_module_descriptor = {
    .abi_version = LDR_MODULE_ABI_VERSION,
    .ctx_size = 0xA8,
    .name = "dry-exec",
    .file_name = "dry-exec.bin",
    .is_executable = 1,
    .elf_type = 3, /* ET_DYN: place inside the loader's reserved image arena. */
    .entry = 0x10,
    .init = 0x20,
    .image_low = 0,
    .image_high = sizeof(image),
    .image_align = 0x1000,
    .segments = segments,
    .segment_count = 1,
    .functions = functions,
    .function_count = sizeof(functions) / sizeof(functions[0]),
    .bias_slot = &bias_slot,
    .runtime_slot = &runtime_slot,
    .build_id = "synthetic-dry-exec",
};
