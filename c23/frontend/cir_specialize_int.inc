/* Integer result/normalization contracts shared by both specialization consumers. */
static bool cir_spec_int_type(CirType t) {
  return t.kind == CIR_INT
      && !(t.flags &(CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
  t.bits > 0 && t.bits <= 64 && t.size > 0 && t.size <= 8;
}

static uint64_t cir_spec_norm(uint64_t v, CirType t) {
  if (t.flags & CIR_BOOL) return v != 0 ? 1ULL : 0ULL;
  if (t.bits >= 64) return v;
  uint64_t mask = (UINT64_C(1) << t.bits) - 1ULL;
  v &= mask;
  if (!(t.flags & CIR_UNSIGNED)) {
    uint64_t sign = UINT64_C(1) << (t.bits - 1u);
    if (v & sign) v |= ~mask;
  }
  return v;
}

static bool cir_spec_same_int_type(CirType a, CirType b) {
  return cir_spec_int_type(a) && cir_spec_int_type(b) &&
  a.bits == b.bits && a.size == b.size &&
  (a.flags &(CIR_UNSIGNED | CIR_BOOL)) == (b.flags &(CIR_UNSIGNED | CIR_BOOL));
}
