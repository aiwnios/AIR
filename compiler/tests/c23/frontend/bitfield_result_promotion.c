struct Bits { unsigned small:2, full:32; };
static struct Bits types;
#define promotes_to_int(expr) _Generic((expr)+1, int:1, default:0)

_Static_assert(promotes_to_int(types.small), "bare field");
_Static_assert(promotes_to_int(types.small = 2), "simple assignment");
_Static_assert(promotes_to_int(types.small += 1), "compound assignment");
_Static_assert(promotes_to_int(++types.small), "prefix increment");
_Static_assert(promotes_to_int(--types.small), "prefix decrement");
_Static_assert(promotes_to_int(((void)0, types.small)), "comma");
_Static_assert(promotes_to_int(1 ? types.small : types.small), "conditional");
_Static_assert(!promotes_to_int(types.full += 1), "full-width field stays unsigned");

int main(void){
  struct Bits bits={1,0};
  if(!(((bits.small += 1) - 3) < 0) || bits.small != 2)return 1;
  if(!(((bits.small = 3) - 4) < 0) || bits.small != 3)return 2;
  if(!(((++bits.small) - 1) < 0) || bits.small != 0)return 3;
  if(!((((void)0, --bits.small) - 4) < 0) || bits.small != 3)return 4;
  return 0;
}
