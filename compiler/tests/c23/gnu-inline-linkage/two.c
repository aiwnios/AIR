#include "fixture.h"
int call_two(void){return external_default(4)+required_inline(5)+(flags()&2);}
int (*address_two(void))(int){return external_default;}
