/*
 * Minimal zero-dependency ELF stub for optional SPIRV-Tools disassembly hooks
 * referenced by Mesa Turnip builds linked against shared libSPIRV-Tools.so.
 * Only used when a user invokes Mesa's debug SPIR-V disassembler; normal
 * Vulkan/Zink shader compilation does not require disassembly output.
 */
#include <stddef.h>
#include <stdint.h>

void *spvContextCreate(int env) {
    (void)env;
    return (void *)0x1;
}

void spvContextDestroy(void *ctx) {
    (void)ctx;
}

int spvBinaryToText(
    const void *ctx,
    const uint32_t *binary,
    size_t word_count,
    uint32_t options,
    void **text,
    void **diagnostic
) {
    (void)ctx;
    (void)binary;
    (void)word_count;
    (void)options;
    if (text) *text = NULL;
    if (diagnostic) *diagnostic = NULL;
    return -1;
}

void spvTextDestroy(void *text) {
    (void)text;
}

void spvDiagnosticDestroy(void *diag) {
    (void)diag;
}

int spvDiagnosticPrint(const void *diag) {
    (void)diag;
    return 0;
}
