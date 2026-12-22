/* Each declaration violates a separate C23 storage/declarator constraint. */
extern constexpr int external = 1;
typedef constexpr int alias;
thread_local constexpr int tls = 1;
constexpr constexpr int duplicate = 1;
constexpr int;
constexpr int uninitialized;
constexpr int left = 1, right = 2;
constexpr int callable(void);
void parameters(constexpr register int named);
void sample(void)
{
    (constexpr thread_local int){1};
    constexpr auto good = 5;
    constexpr auto int not_inferred = 5;
    (constexpr int){good};
}
