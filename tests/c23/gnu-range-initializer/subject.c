#include <stddef.h>

int symbols[3];
struct cell {
    unsigned char kind;
    int *link;
    unsigned char code;
};
struct cell cells[4] = {
    [0 ... 3] = {.kind=1, .link=&symbols[1], .code=2},
    [1].kind=3, [2].link=&symbols[2], [3]={.kind=9},
};
static char text[3][4] = {[0 ... 2]="abc", [1][1]='x'};

struct state { int a, b, c; };
static struct state saved={1,2,3};
static struct state constant_objects[3] = {
    [0 ... 2] = (struct state){1,2,3}, [1].b=7
};

static int count[8];
static int mark(int n)
{
    count[n]++;
    return n+10;
}
static struct state produce(void)
{
    return (struct state){mark(1),mark(2),mark(3)};
}
static void reset(void) { for (int i=0;i<8;i++) count[i]=0; }

static int check_static(void)
{
    for (int i=0;i<4;i++) {
        const unsigned char *raw=(const unsigned char *)&cells[i];
        for (size_t p=1;p<offsetof(struct cell,link);p++) if (raw[p]) return 1;
        for (size_t p=offsetof(struct cell,code)+1;p<sizeof(struct cell);p++)
            if (raw[p]) return 2;
    }
    if (cells[0].kind!=1 || cells[1].kind!=3 || cells[1].code!=2 ||
        cells[2].link!=&symbols[2] || cells[3].kind!=9 || cells[3].link ||
        cells[3].code ||
        cells[0].link!=&symbols[1] || cells[1].link!=&symbols[1]) return 3;
    if (text[0][1]!='b' || text[1][0]!='a' || text[1][1]!='x' ||
        text[1][2]!='c' || text[1][3] || text[2][1]!='b') return 4;
    if (constant_objects[0].b!=2 || constant_objects[1].a!=1 ||
        constant_objects[1].b!=7 || constant_objects[1].c!=3) return 5;
    return 0;
}
static int check_runtime(void)
{
    struct state a[4] = {
        [0 ... 3] = {mark(1),mark(2),mark(3)},
        [1].b=mark(4), [2]={mark(5)}
    };
    if (a[0].a!=11 || a[0].b!=12 || a[0].c!=13 ||
        a[1].a || a[1].b!=14 || a[1].c ||
        a[2].a!=15 || a[2].b || a[2].c ||
        a[3].a!=11 || a[3].b!=12 || a[3].c!=13) return 6;
    for (int i=1;i<=5;i++) if (count[i]!=1) return 7;
    reset();

    struct state b[4] = {[0 ... 3]=produce(),[0 ... 3].b=mark(4)};
    for (int i=0;i<4;i++) if (b[i].a || b[i].b!=14 || b[i].c) return 8;
    if (count[1] || count[2] || count[3] || count[4]!=1) return 9;
    reset();

    struct state c[4] = {[0 ... 3]=produce(),[1].b=99,[2]={55}};
    if (c[0].a!=11 || c[0].c!=13 || c[1].a || c[1].b!=99 ||
        c[2].a!=55 || c[3].c!=13 || count[1]!=1 ||
        count[2]!=1 || count[3]!=1) return 10;
    reset();

    struct state copy[3] = {[0 ... 2]=saved,[1].b=(saved.a=9)};
    /* An aggregate range snapshots its selected value once, rather than
       retaining a pointer and rereading saved after another initializer. */
    if (copy[0].a!=copy[2].a || copy[0].b!=2 || copy[2].c!=3 ||
        copy[1].a || copy[1].b!=9 || copy[1].c || saved.a!=9) return 11;

    int nested[3][6] = {[1 ... 2][1 ... 3]=mark(6),17,18,[1][2]=7};
    if (nested[0][1] || nested[1][1]!=16 || nested[1][2]!=7 ||
        nested[1][3]!=16 || nested[1][4] || nested[2][1]!=16 ||
        nested[2][2]!=16 || nested[2][3]!=16 || nested[2][4]!=17 ||
        nested[2][5]!=18 || count[6]!=1) return 12;

    for (int i=0;i<4;i++) {
        int each[4] = {[0 ... 3]=(i%2?mark(4):mark(5)),[1]=77};
        if (each[0]!=(i%2?14:15) || each[1]!=77 ||
            each[2]!=each[0] || each[3]!=each[0]) return 13;
    }
    if (count[4]!=2 || count[5]!=2) return 14;

    struct state single[1] = {[0 ... 0]={mark(1),mark(2),3},[0].b=7};
    if (single[0].a!=11 || single[0].b!=7 || single[0].c!=3 ||
        count[1]!=1 || count[2]) return 15;

    struct bits { unsigned a:3, b:5; };
    struct bits packed[3] = {[0 ... 2].b=mark(1),[1].a=3};
    if (packed[0].b!=11 || packed[1].b!=11 || packed[1].a!=3 ||
        packed[2].b!=11 || count[1]!=2) return 16;
    return 0;
}
int main(void) { int a=check_static(); return a?a:check_runtime(); }
