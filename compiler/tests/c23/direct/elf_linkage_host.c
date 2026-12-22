extern int optional_score(void), weak_score(void), alias_score(void), tls_score(void);
extern long data_score(void);
#ifdef OVERRIDE
int optional_data = 53;
int optional_call(int n) { return n * 11; }
int weak_function(int n) { return n - 5; }
int weak_data = 9;
int weak_alias(int n) { return 100 + n; }
long object_weak = 200;
enum { OPTIONAL=97, WEAK=14, ALIAS=130, DATA=246 };
#else
enum { OPTIONAL=0, WEAK=22, ALIAS=36, DATA=69 };
#endif
struct pt_regs { unsigned long ax; };
extern long noarg_stub(const struct pt_regs *);
int main(void) {
    if (optional_score() != OPTIONAL) return 1;
    if (weak_score() != WEAK) return 2;
    if (alias_score() != ALIAS) return 3;
    if (data_score() != DATA) return 4;
    if (tls_score() != 90) return 5;
    if (noarg_stub(&(struct pt_regs){.ax=99}) != 23) return 6;
    return 0;
}
