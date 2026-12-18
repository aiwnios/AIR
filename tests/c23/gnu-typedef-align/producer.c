#include "fixture.h"
struct Pair make(unsigned tag,low_t value){ return (struct Pair){tag,value}; }
low_t read_pair(struct Pair p){ return p.value+p.tag; }
