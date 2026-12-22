static char inferred[] = _Generic(0, default: ("word"));
static char wrapped[] = { _Generic(0, default: ("ab")), };
static char bounded[3] = (_Generic(0, int: "xyz"));
static struct Wrapped { char text[4]; } nested = { _Generic(0, int: "end") };

int main(void){
  int i=0;
  char local[] = _Generic(i++, int: ("local"), default: "wrong");
  return i!=0 || sizeof(inferred)!=5 || inferred[3]!='d' || inferred[4]!=0 ||
         sizeof(wrapped)!=3 || wrapped[1]!='b' || wrapped[2]!=0 ||
         sizeof(bounded)!=3 || bounded[2]!='z' || nested.text[2]!='d' ||
         nested.text[3]!=0 || sizeof(local)!=6 || local[0]!='l' || local[5]!=0;
}
