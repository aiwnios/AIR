struct features { int prefix; unsigned char bits[16]; };
struct features feature_table = { .prefix=111, .bits={[3]=2, [7]=0, [14]=2} };
int query(int *, int *);
int main(void)
{
    int route = 0, calls = 0;
#if IMPLICIT_FALLTHROUGH
    const int fallthrough=10;
#else
    const int fallthrough=1000;
#endif
    if(query(&route,&calls)!=fallthrough*10000+(1-10)*100+2+10 || route!=3 || calls!=3)
        return 1;
    route = 1;
    calls = 0;
    if(query(&route,&calls)!=10*10000+(1-10)*100+2+10 || route!=4 || calls!=3)
        return 2;
    feature_table.bits[7]=2;
    route = 3;
    calls = 0;
    if(query(&route,&calls)!=10*10000+(1+10)*100+2+10 || route!=6 || calls!=3)
        return 3;
    return 0;
}
