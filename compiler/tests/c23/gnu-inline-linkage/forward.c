struct record {
    int sentinel;
    union { struct { unsigned char adjacent, bytes[4]; } member; long align; } nested;
};
static struct record object;
static unsigned evaluations, selections;
/* Use the weak symbol from the inline body through normal external linkage.
   A strong host definition can select either pointer and inspect the call. */
extern unsigned char *pick_bytes(unsigned char *, unsigned char *, unsigned) __attribute__((weak));
extern inline __attribute__((gnu_inline, always_inline))
unsigned char *forward_bytes(struct record *r,unsigned selected) {
    return pick_bytes(r->nested.member.bytes,&r->nested.member.adjacent,selected);
}
static struct record *get_object(void){++evaluations;return &object;}
static unsigned get_selection(void){return selections++;}
int check_forward_bytes(void) {
    object.nested.member.adjacent=35;
    object.nested.member.bytes[0]=59;
    unsigned char *p=forward_bytes(get_object(),get_selection());
    if(p!=object.nested.member.bytes||*p!=59)return 1;
    p=forward_bytes(get_object(),get_selection());
    if(p!=&object.nested.member.adjacent||*p!=35)return 2;
    return evaluations!=2||selections!=2;
}
#ifdef ADDRESS_TAKEN
typedef unsigned char *forward_fn(struct record *, unsigned);
forward_fn *forward_pointer(void){return &forward_bytes;}
#endif
