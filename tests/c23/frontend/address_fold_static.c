static int leaf;
int global;
int self[] = { "hello" ? 6 : -1, &self ? 42 : -1 };
int present = &leaf ? 31 : 9;
int widened = (int)(((char *)&global) ? 42UL : 17UL);
int null_case = (int *)0 ? 1 : 7;
int neq_case = (&leaf != 0) ? 12 : 13;
int eq_case = (&leaf == 0) ? 12 : 13;
bool yes = !!&leaf;
bool no = !(char *)0 && (char *)0;
int short_circuit = &leaf || 1 / 0;

int main(void) {
    return self[0] != 6 || self[1] != 42 || present != 31 || widened != 42 ||
           null_case != 7 || neq_case != 12 || eq_case != 13 ||
           !yes || no || short_circuit != 1;
}
