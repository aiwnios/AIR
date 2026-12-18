typedef float fp2 __attribute__((vector_size(8)));
typedef float fp4 __attribute__((vector_size(16)));
extern fp2 swap(fp2);
extern fp2 host(fp2);
extern float math_pair(fp2,int);
extern int compare_wide(fp2,fp2);
struct two { float a,b; };
struct two mapped(struct two);
struct two native(struct two);
