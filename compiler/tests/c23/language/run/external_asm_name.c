extern int original_name(int) __asm__("our_symbol" "_v2");
extern int original_object __asm__("our_variable_v2");
int original_name(int x) { return x + original_object; }
int original_object = 7;

int main(void) {
    return original_name(3)!=10;
}
