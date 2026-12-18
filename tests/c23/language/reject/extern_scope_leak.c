void seen_here(void) { extern int elsewhere; (void)elsewhere; }
int not_here(void) { return elsewhere; }
