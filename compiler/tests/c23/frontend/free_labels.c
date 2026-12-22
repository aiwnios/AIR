typedef int alias;

int f(int n)
{
  jump: int v = 7;
  other: alias: ;
  switch (n) {
  case 0: int x = 1; v += x; break;
  case 1: ;
  default:
  }
  {
    suppressed: __extension__ int ok = 0;
    v += ok;
  }
  return v;
  end:
}

int main(void)
{
  return f(0)!=8 || f(1)!=7 || f(2)!=7;
}
