struct table { int prefix; int entries[4]; } table = { 111, { 5, 7, 9, 11 } };

int *direct(void);
int *entry_alias(void);
int evaluate_arguments(int *);

int main(void)
{
    int counter = 2;
    if (direct() != &table.entries[2] || *direct() != 9)
        return 1;
    if (entry_alias() != &table.entries[0] || *entry_alias() != 5)
        return 2;
    if (evaluate_arguments(&counter) != (2 - 3) + (19 + 19 + 3) + 18 || counter != 4)
        return 3;
    return 0;
}
