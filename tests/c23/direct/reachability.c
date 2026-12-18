static inline int not_needed(void){__asm__(".p2align 6");return 11;}
static inline int dead_leaf(void){return not_needed();}
static inline int direct_leaf(void){return 3;}
static inline int direct_root(void){return direct_leaf()+1;}
static inline int address_taken(void){return 8;}
static int (*volatile indirect)(void)=address_taken;
static inline int asm_referenced(void){return 13;}
extern int from_asm(void);
__asm__(".text\n.globl from_asm\nfrom_asm:\njmp asm_referenced");
static inline int used_only(void) __attribute__((used));
static inline int used_only(void){return 17;}
static inline int retained_fn(void) __attribute__((retain));
static inline int retained_fn(void){return 19;}
static int retained_data __attribute__((retain))=23;
int main(void){return direct_root()+indirect()+from_asm()!=25;}
/* After a reference to a named tag, these attributes belong to the
   declared object, not to all objects of the tag type. */
struct payload { int n; };
enum status_code { status_ready = 1 };
static struct payload __attribute__((used,retain)) retained_payload = {5};
static enum status_code __attribute__((used,retain)) retained_status = status_ready;
static struct payload plain_payload __attribute__((used,section(".data.plain_payload"))) = {7};
