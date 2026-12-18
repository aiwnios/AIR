struct Entry { int tag; long count; };
struct Entry { int tag; long count; };
int main(void) { volatile struct Entry e = {2,13}; return e.tag + e.count != 15; }
