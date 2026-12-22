#include "fixture.h"
int call_one(void){return external_default(1)+required_inline(2)+(flags()&2);}
int (*address_one(void))(int){return required_inline;}
