#include "gnu_short_enums.h"

struct record make_record(enum tiny kind, enum medium range) {
    return (struct record){.lead = 3, .kind = kind, .tail = 5, .range = range};
}
