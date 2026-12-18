int external_default(int v){return 100+v;}
int required_inline(int v){return 200+v;}
int call_one(void),call_two(void);
int (*address_one(void))(int);
int (*address_two(void))(int);
int main(void){
    return call_one()!=125||call_two()!=131||address_one()!=required_inline||address_two()!=external_default;
}
