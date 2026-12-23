/* Differential layout probe: the same source is compiled by AIRcc, GCC and
 * Clang, and the printed facts must match exactly. It exercises aggregate
 * size/alignment, ordinary member offsets, arrays (element size/count/stride)
 * and bit-field offset/width (measured by setting the field to all ones and
 * inspecting the object bytes, so no compiler extension is required). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NOINLINE __attribute__((noinline))

struct Point { char c; int i; double d; };
struct Nested { char a; struct Point p; short s[3]; };
union Overlap { char c; double d; int i; };
struct Arrays { int a[2][3]; char tail; };
struct Mixed { char c; long double ld; char d; };
struct Bits { unsigned a:3; unsigned b:5; signed c:7; uint16_t d:9; unsigned e; };
struct Packed { char c; int i; } __attribute__((packed));
struct PackedBits { unsigned a:3; unsigned b:5; } __attribute__((packed));
struct Preceded { char c; unsigned b:5; };
struct Anon { int x; union { int y; char z[4]; }; struct { short s; char t; }; };
struct Flex { int n; char data[]; };
struct Aligned { char c; _Alignas(16) int i; };
typedef int Vec4 __attribute__((vector_size(16)));
struct WithVec { char c; Vec4 v; };

static void type(const char *name, size_t size, size_t align) {
  printf("type %s size=%zu align=%zu\n", name, size, align);
}
static void member(const char *name, size_t offset) {
  printf("member %s offset=%zu\n", name, offset);
}
static void array(const char *name, size_t bytes, size_t element, size_t count) {
  printf("array %s bytes=%zu element=%zu count=%zu stride=%zu\n",
         name, bytes, element, count, count ? bytes / count : 0);
}
/* Every bit set in the member is visible in the object; report the absolute
 * first bit and the width, matching offset*8+bit_offset/bit_width. */
static void bits(const char *name, const void *object, size_t bytes) {
  const unsigned char *p = object;
  size_t first = SIZE_MAX, last = 0;
  for (size_t i = 0; i < bytes; ++i)
    for (unsigned j = 0; j < 8; ++j)
      if (p[i] & (1u << j)) {
        if (first == SIZE_MAX) first = i * 8 + j;
        last = i * 8 + j;
      }
  printf("bits %s first=%zu width=%zu\n", name, first, last - first + 1);
}

#define SHOW_BITS(T, member) do { \
  T object; memset(&object, 0, sizeof object); object.member = ~(unsigned)0; \
  bits(#T "." #member, &object, sizeof object); \
} while (0)
#define SHOW_BITS_SIGNED(T, member) do { \
  T object; memset(&object, 0, sizeof object); object.member = -1; \
  bits(#T "." #member, &object, sizeof object); \
} while (0)

int main(void) {
  type("Point", sizeof(struct Point), _Alignof(struct Point));
  member("Point.c", offsetof(struct Point, c));
  member("Point.i", offsetof(struct Point, i));
  member("Point.d", offsetof(struct Point, d));

  type("Nested", sizeof(struct Nested), _Alignof(struct Nested));
  member("Nested.a", offsetof(struct Nested, a));
  member("Nested.p", offsetof(struct Nested, p));
  member("Nested.s", offsetof(struct Nested, s));
  array("Nested.s", sizeof(((struct Nested *)0)->s),
        sizeof(((struct Nested *)0)->s[0]),
        sizeof(((struct Nested *)0)->s) / sizeof(((struct Nested *)0)->s[0]));

  type("Overlap", sizeof(union Overlap), _Alignof(union Overlap));
  member("Overlap.c", offsetof(union Overlap, c));
  member("Overlap.d", offsetof(union Overlap, d));
  member("Overlap.i", offsetof(union Overlap, i));

  type("Arrays", sizeof(struct Arrays), _Alignof(struct Arrays));
  member("Arrays.a", offsetof(struct Arrays, a));
  member("Arrays.tail", offsetof(struct Arrays, tail));
  array("Arrays.a", sizeof(((struct Arrays *)0)->a),
        sizeof(((struct Arrays *)0)->a[0]),
        sizeof(((struct Arrays *)0)->a) / sizeof(((struct Arrays *)0)->a[0]));
  array("Arrays.a[0]", sizeof(((struct Arrays *)0)->a[0]),
        sizeof(((struct Arrays *)0)->a[0][0]),
        sizeof(((struct Arrays *)0)->a[0]) / sizeof(((struct Arrays *)0)->a[0][0]));

  type("Mixed", sizeof(struct Mixed), _Alignof(struct Mixed));
  member("Mixed.c", offsetof(struct Mixed, c));
  member("Mixed.ld", offsetof(struct Mixed, ld));
  member("Mixed.d", offsetof(struct Mixed, d));

  type("Bits", sizeof(struct Bits), _Alignof(struct Bits));
  SHOW_BITS(struct Bits, a);
  SHOW_BITS(struct Bits, b);
  SHOW_BITS_SIGNED(struct Bits, c);
  SHOW_BITS(struct Bits, d);
  SHOW_BITS(struct Bits, e);

  type("Packed", sizeof(struct Packed), _Alignof(struct Packed));
  member("Packed.c", offsetof(struct Packed, c));
  member("Packed.i", offsetof(struct Packed, i));
  type("PackedBits", sizeof(struct PackedBits), _Alignof(struct PackedBits));
  SHOW_BITS(struct PackedBits, a);
  SHOW_BITS(struct PackedBits, b);
  type("Preceded", sizeof(struct Preceded), _Alignof(struct Preceded));
  member("Preceded.c", offsetof(struct Preceded, c));
  SHOW_BITS(struct Preceded, b);

  type("Anon", sizeof(struct Anon), _Alignof(struct Anon));
  member("Anon.x", offsetof(struct Anon, x));
  member("Anon.y", offsetof(struct Anon, y));
  member("Anon.z", offsetof(struct Anon, z));
  member("Anon.s", offsetof(struct Anon, s));
  member("Anon.t", offsetof(struct Anon, t));

  type("Flex", sizeof(struct Flex), _Alignof(struct Flex));
  member("Flex.n", offsetof(struct Flex, n));
  member("Flex.data", offsetof(struct Flex, data));

  type("Aligned", sizeof(struct Aligned), _Alignof(struct Aligned));
  member("Aligned.c", offsetof(struct Aligned, c));
  member("Aligned.i", offsetof(struct Aligned, i));

  type("WithVec", sizeof(struct WithVec), _Alignof(struct WithVec));
  member("WithVec.c", offsetof(struct WithVec, c));
  member("WithVec.v", offsetof(struct WithVec, v));
  puts("LAYOUT_PROBE_DONE");
  return 0;
}
