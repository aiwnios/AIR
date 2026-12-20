/* Activates the frontend's final instruction-span verifier, separate from the
   ordinary driver and the initial inline-instruction measurement. */
int main(void) {
    __asm__ volatile ("nop; .p2align 3,,1; nop");
    return 0;
}
