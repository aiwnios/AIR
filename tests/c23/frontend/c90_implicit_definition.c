/* The names set the ABI argument order. Only f and s have declarations:
   s arrives promoted to int and f arrives promoted to double. */
int combine(int, double, int, int);
combine(x, f, s, y)
  signed char s;
  float f;
{
  return x == 300 && y == -240 && f == 3.5f && s == -123;
}

noparams() { return 11; }
prototyped(int a) { return a+4; }
int sum(a,b) { return a+b; }

int main(void) {
  return !(combine(300,3.5,-123,-240) && noparams()==11 &&
           prototyped(2)==6 && sum(-300,700)==400);
}
