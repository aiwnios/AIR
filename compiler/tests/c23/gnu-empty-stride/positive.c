typedef struct {} empty;
typedef union {} empty_union;
struct tag { char prefix; empty arr[9]; char suffix; };
_Static_assert(sizeof(empty)==0 && __builtin_offsetof(struct tag,suffix)==1, "empty layout");
static int checks(empty *p, empty_union *u, int n) {
    typeof(p+0) start=p;
    int count=0;
    empty (*row)[n]=(void *)p;
    if (p+ ++count!=start || count!=1 || 5+p!=start || p-7!=start) return 1;
    if (&p[4]!=start || p++!=start || ++p!=start) return 2;
    p-=++count;
    if (p!=start || count!=2 || (void *)(row+3)!=(void *)start) return 3;
    return u+1!=u;
}
int main(void) {
    char backing;
    return checks((void *)&backing,(void *)&backing,4);
}
