enum tiny { first = 0, last = 255 };
enum medium { below = -128, above = 128 };
enum signed_tiny { min_byte = -128, max_byte = 127 };
enum word { below_short = -32769, max_short = 32767 };
enum __attribute__((packed)) packed { packed_value = 64 };
enum fixed : long long { fixed_value = 1 };
struct record { char lead; enum tiny kind; char tail; enum medium range; };
struct record make_record(enum tiny kind, enum medium range);
