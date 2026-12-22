struct Cell { long value; int tag; };
struct Table { unsigned size; struct Cell *array; int tag; };
const struct Cell *slow(struct Table *, unsigned);
int hit_nested(struct Table *t, unsigned k, int integer) {
    const struct Cell *s;
    if (integer ? (t->tag != 7 ? (s = 0, 0) :
          (s = k < t->size ? &t->array[k] : slow(t, k), s->tag != 0)) :
          (t->tag != 7 ? (s = 0, 0) : (s = slow(t, k), s->tag != 0)))
        return (int)s->value;
    return -1;
}
int hit_branches(struct Table *t, unsigned k, int integer) {
    const struct Cell *s;
    if (t->tag != 7) return -1;
    if (integer && k < t->size) s = &t->array[k];
    else s = slow(t, k);
    if (s->tag) return (int)s->value;
    return -1;
}
