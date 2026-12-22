/* Addressable data must never sit at an odd address on s390x: larl encodes
 * only a halfword displacement. The second literal would otherwise land at
 * .rodata+3 and the pointer would round down to the NUL terminating "A=". */
int main(void) {
  const char *x = "A=";
  const char *y = "B=";
  return (x[0] == 'A' && x[1] == '=' && y[0] == 'B' && y[1] == '=') ? 0 : 1;
}
