/* File-scope private storage with different liveness roots. */
static int unused_array[8] = {1,2,3,4,5,6,7,8};
static int unused_inline_data[4] = {9,8,7,6};
static inline int dead_inline(void) { return unused_inline_data[0]; }

/* Referenced by source-authored assembler text only. */
static int asm_data[2] = {11,22};
__asm__(".pushsection .air_asm_probe,\"aw\"\n"
        ".globl asm_data_ref\n"
        "asm_data_ref:\n"
        ".quad asm_data\n"
        ".popsection");

/* Metadata, retain and assembler-name roots. */
static int retained_data __attribute__((used)) = 5;
static int kept_section __attribute__((section(".data.keep"))) = 6;
static int asm_named __asm__("asm_named_obj") = 3;
static int referenced_data[2] = {1,2};

int kept_live = 7;

int read_referenced(void) { return referenced_data[0]; }
int main(void) {
    return !(read_referenced() == 1 && kept_live == 7 && retained_data == 5 &&
             kept_section == 6 && asm_named == 3 && asm_data[0] == 11);
}
