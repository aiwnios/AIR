#!/usr/bin/env python3
"""Z3 obligations transcribed from the AIR sort kernels in include/air/sort.h.

Unbounded-in-length inductive transition checks (under explicit contracts),
full-width node-power arithmetic, and separately bounded whole-record replay.
See docs/air-sort-validation.md for exact coverage and assumptions.
"""
import hashlib
from pathlib import Path
import re
import sys
import z3


# Stale model checks should not quietly pass after the C source changes.
# Comments/whitespace can change freely; inspect and update the corresponding
# proof, then refresh its digest, when a checked kernel changes intentionally.
SOURCE_MODELS = (
    ('node power',
     'static inline unsigned air_sort_node_power(', '#define AIR_DEFINE_SORT(',
     '48e364665843ba6d39dc9907c33c689997754244934df8975e80bfd6c5191fbf'),
    ('swap',
     'static inline void NAME##_cswap(', 'static inline void NAME##_reverse(',
     'd9f97f5447d7a61fed6320b30a4fd593d02d768db3387533f524d361170de26a'),
    ('reverse',
     'static inline void NAME##_reverse(', 'static inline void NAME##_sort_small5(',
     '1b0f9fada808ba687b64505cae39bdc0736b21620c20c8e8d2573e94b18c5cc3'),
    ('small networks',
     'static inline void NAME##_sort_small5(', 'static void NAME##_insertion_sort(',
     '748b8270c63aebdca1c0eff8c2878b98ddbc8b1ea5c8bfcc9aa259f737f8049f'),
    ('median',
     'static inline NAME##_elem_t NAME##_med3(', 'static inline NAME##_elem_t NAME##_pick_pivot(',
     '50752ce292cd3378fe55f3c848f5a49b723b371dd25fb36fc69daec4379231f1'),
    ('rotation and bounds',
     'static void NAME##_rotate(', 'static void NAME##_merge(',
     'cc358218005c6565e2bf3bebdf63e3476f5ce79a671ad1fc4901b467042942d5'),
    ('buffered merge',
     'static void NAME##_merge(', 'static void NAME##_mergesort(',
     'b222a4c9c9f117a5f818574f39ef91675a6d55ca423511983950c95464acb4ee'),
    ('Fluxsort',
     'static void NAME##_fluxsort(', 'static void NAME(NAME##_elem_t',
     '34a1b56b819b279dc58c88f03a1181252a0dc9d76e75ccd81558b699f3c15d00'),
    ('run stack',
     'static void NAME(NAME##_elem_t', '#endif',
     'acb9eb52531261944a310b4dd71122ee274e80aa31eb4553879d9ac0674e65be'),
)


def check_source_models():
    src = (Path(__file__).resolve().parents[2] / "include/air/sort.h").read_text()
    src = re.sub(r"/\*.*?\*/|//[^\n]*", "", src, flags=re.DOTALL)
    src = re.sub(r"\\\s*\n", "\n", src)
    for label, first, last, expected in SOURCE_MODELS:
        start = src.find(first)
        end = src.find(last, start + len(first)) if start >= 0 else -1
        canonical = "".join(src[start:end].split()) if end >= 0 else ""
        if hashlib.sha256(canonical.encode()).hexdigest() != expected:
            sys.exit(f"FAIL [{label}]: include/air/sort.h changed; review its Z3 model")


def bv_lt(a, b, signed=True):
    return a < b if signed else z3.ULT(a, b)


def bv_le(a, b, signed=True):
    return a <= b if signed else z3.ULE(a, b)


checks = 0


def check_unsat(solver, label):
    global checks
    solver.set(timeout=20_000)
    res = solver.check()
    if res != z3.unsat:
        print(f"FAIL [{label}]: solver returned {res}", file=sys.stderr)
        if res == z3.sat:
            print(solver.model(), file=sys.stderr)
        if res == z3.unknown:
            print(solver.reason_unknown(), file=sys.stderr)
        sys.exit(1)
    checks += 1


def prove(label, assumptions, property_):
    solver = z3.Solver()
    solver.add(*assumptions, z3.Not(property_))
    check_unsat(solver, label)


def prove_node_power():
    # air_sort_node_power: the unscaled numerators are twice the midpoints.
    n, start, n1, n2 = z3.Ints("n start n1 n2")
    domain = [2 <= n, n <= 1 << 63, start >= 0, n1 > 0, n2 > 0,
              start + n1 + n2 <= n]
    left = 2 * start + n1
    right = left + n1 + n2
    scale = 1 << 63
    prove("node power: width of exact fast-path intermediates", domain,
          z3.And(0 < left, left < right, right < 2 * n, 2 <= right - left,
                 right <= (1 << 64) - 1, right * scale < 1 << 127,
                 right * scale < n * (1 << 64),
                 (right - left) * scale >= n))

    # The portable loop only continues when both leading digits are the same.
    # Check the transition at any iteration, not just 8-bit examples.
    l, r = z3.Ints("l r")
    residues = [2 <= n, n <= 1 << 63, 0 <= l, l < r, r < 2 * n]
    shared = z3.Or(l >= n, r < n)
    ln = 2 * z3.If(l >= n, l - n, l)
    rn = 2 * z3.If(l >= n, r - n, r)
    prove("node power: portable break and non-wrapping shifts", residues,
          z3.And(z3.Not(shared) == z3.And(l < n, r >= n),
                 z3.Implies(shared, z3.And(0 <= ln, ln < rn, rn < 2 * n,
                                           rn < 1 << 64,
                                           rn - ln == 2 * (r - l)))))

    # If k bits remain, floor(x*2^(k-1)/n) is what the wide branch
    # computes at k=64. The displayed equality is the exact Euclidean
    # quotient decomposition: the low term is in [0, n * 2^(k-1)), so
    # dividing by positive n preserves the high digit. At k=1 the residual
    # is the ordinary remainder. Each check is linear integer arithmetic.
    x = z3.Int("x")
    d = z3.If(x >= n, 1, 0)
    reduced = z3.If(x >= n, x - n, x)
    base = [2 <= n, n <= 1 << 63, 0 <= x, x < 2 * n]
    prove("node power: last digit exact quotient/remainder", base,
          z3.And(x == z3.If(d == 1, n, 0) + reduced,
                 0 <= reduced, reduced < n))
    for k in range(2, 65):
        high = 1 << (k - 1)
        low_term = 2 * reduced * (high // 2)
        prove(f"node power: exact fast/portable digit k={k}", base,
              z3.And(x * high == z3.If(d == 1, n * high, 0) + low_term,
                     0 <= low_term, low_term < n * high))

    # Construct and check the separation lower bound after every matched
    # digit; at 62 matches it is >= 2^63, so two residues cannot share a
    # bucket of width at most 2^63 for digit 63.
    for matches in range(62):
        prove(f"node power: separation after {matches + 1} matches",
              [*residues, shared, r - l >= 2 << matches],
              rn - ln >= 2 << (matches + 1))
    prove("node power: differing digit reached by 63", [*residues, r - l >= 1 << 63],
          z3.Not(shared))

    # The wide branch uses clz(a^b)+1: higher equal bits leave a zero in
    # the xor, and the first different bit gives precisely the node power.
    a, b = z3.BitVecs("a b", 64)
    zx = a ^ b
    for bit in range(64):
        high_equal = z3.BoolVal(True) if bit == 63 else (
            z3.Extract(63, bit + 1, a) == z3.Extract(63, bit + 1, b))
        different = z3.Extract(bit, bit, a) != z3.Extract(bit, bit, b)
        prove(f"node power: first differing bit {bit} matches clz", [high_equal, different],
              z3.And(z3.UGE(zx, 1 << bit),
                     z3.ULE(zx, (1 << (bit + 1)) - 1)))

    # All three pushes after the first have identical guards. Induction:
    # sentinel has power 0; a retained entry at index i has power >= i.
    # If top>1, the continue/merge guard only stops below 65 with last<p.
    top, last, p = z3.Ints("top last p")
    state = [1 <= top, top <= 65, top - 1 <= last, last <= 63,
             1 <= p, p <= 63,
             z3.Implies(top == 1, last == 0)]
    pop = z3.And(top > 1, z3.Or(last >= p, top >= 65))
    prove("Powersort: pop reads and decreases a valid top", [*state, pop],
          z3.And(0 <= top - 2, top - 1 < 66, 1 <= top - 1, top - 1 < top))
    prove("Powersort: push stays in runs[66], extends strict power order",
          [*state, z3.Not(pop)],
          z3.And(0 <= top, top < 66, top + 1 <= 65, last < p, p >= top))
    i, m1, j, m2 = z3.Ints("i m1 j m2")
    prove("Powersort: merging stack neighbors keeps the same run extent",
          [0 <= i, m1 > 0, m2 > 0, i + m1 == j, j + m2 <= n, n <= 1 << 63],
          z3.And(i + (m1 + m2) == j + m2, m1 + m2 <= n))
    print("[Z3] node power: full-width digits/overflow/termination and run-stack bounds UNSAT")


def cswap(arr, i, j, signed):
    va_k, va_id = arr[i]
    vb_k, vb_id = arr[j]
    sw = bv_lt(vb_k, va_k, signed)
    arr[i] = (z3.If(sw, vb_k, va_k), z3.If(sw, vb_id, va_id))
    arr[j] = (z3.If(sw, va_k, vb_k), z3.If(sw, va_id, vb_id))


NETWORKS = {
    2: [(0, 1)],
    3: [(0, 1), (1, 2), (0, 1)],
    4: [(0, 1), (2, 3), (1, 2), (0, 1), (2, 3), (1, 2)],
    5: [(0, 1), (2, 3), (1, 2), (3, 4), (0, 1), (2, 3), (1, 2), (3, 4), (0, 1), (2, 3)],
}


def prove_small_networks():
    for signed in (True, False):
        for n, pairs in NETWORKS.items():
            s = z3.Solver()
            arr = [(z3.BitVec(f"k_{i}", 32), z3.BitVecVal(i, 8)) for i in range(n)]
            for i, j in pairs:
                cswap(arr, i, j, signed)

            bad_parts = []
            for i in range(n - 1):
                ki, idi = arr[i]
                kj, idj = arr[i + 1]
                # Violates sortedness OR violates strict stability
                bad_parts.append(z3.Not(bv_le(ki, kj, signed)))
                bad_parts.append(z3.And(ki == kj, z3.UGT(idi, idj)))
            # Must be a permutation of {0..n-1}
            for orig in range(n):
                bad_parts.append(z3.Not(z3.Or([arr[pos][1] == orig for pos in range(n)])))

            s.add(z3.Or(bad_parts))
            check_unsat(s, f"sort_small5_n{n}_{'signed' if signed else 'unsigned'}")
    print("[Z3-PROOF] sort_small5() N=2..5 (signed & unsigned): sorted + permutation + stability: UNSAT (PROVED).")


def prove_med3():
    for signed in (True, False):
        s = z3.Solver()
        a, b, c = z3.BitVecs("a b c", 64)
        ab = bv_lt(b, a, signed)
        lo = z3.If(ab, b, a)
        hi = z3.If(ab, a, b)
        hc = bv_lt(c, hi, signed)
        m1 = z3.If(hc, c, hi)
        lm = bv_lt(m1, lo, signed)
        med = z3.If(lm, lo, m1)

        is_member = z3.Or(med == a, med == b, med == c)
        at_least_one_le = z3.Or(bv_le(a, med, signed), bv_le(b, med, signed), bv_le(c, med, signed))
        at_least_one_ge = z3.Or(bv_le(med, a, signed), bv_le(med, b, signed), bv_le(med, c, signed))
        # Also cannot be strictly less than two inputs or strictly greater than two inputs.
        cnt_lt = z3.Sum([z3.If(bv_lt(x, med, signed), 1, 0) for x in (a, b, c)])
        cnt_gt = z3.Sum([z3.If(bv_lt(med, x, signed), 1, 0) for x in (a, b, c)])
        s.add(z3.Not(z3.And(is_member, at_least_one_le, at_least_one_ge, cnt_lt <= 1, cnt_gt <= 1)))
        check_unsat(s, f"med3_{'signed' if signed else 'unsigned'}")
    print("[Z3-PROOF] med3() exact median property (64-bit signed & unsigned): UNSAT (PROVED).")


def prove_partition_geometry():
    # Both the <= and the strict-< loops have exactly these stores and
    # pointer increments. Previously committed prefix cells stay intact;
    # an in-place write cannot change a future read, even when discarded.
    n, i, pl, pr, j = z3.Ints("n i pl pr j")
    take = z3.Bool("take")
    src = z3.Array("src", z3.IntSort(), z3.IntSort())
    buf = z3.Array("buf", z3.IntSort(), z3.IntSort())
    bounds = [0 <= i, i < n, 0 <= pl, 0 <= pr, pl + pr == i]
    pl1 = pl + z3.If(take, 1, 0)
    pr1 = pr + z3.If(take, 0, 1)
    v = src[i]
    src1 = z3.Store(src, pl, v)
    buf1 = z3.Store(buf, pr, v)
    prove("partition: both stores in bounds and counters conserve length", bounds,
          z3.And(pl <= i, pr <= i, pl < n, pr < n,
                 pl1 >= pl, pr1 >= pr, pl1 + pr1 == i + 1))
    prove("partition: committed records and not-yet-read input unchanged", bounds,
          z3.And(z3.Implies(z3.Or(z3.And(0 <= j, j < pl),
                                  z3.And(i < j, j < n)), src1[j] == src[j]),
                 z3.Implies(z3.And(0 <= j, j < pr), buf1[j] == buf[j]),
                 z3.If(take, src1[pl1 - 1], buf1[pr1 - 1]) == v))
    prove("partition: memcpy joins exactly the two prefixes",
          [0 <= pl, 0 <= pr, pl + pr == n, 0 <= j, j < pr],
          z3.And(pl <= pl + j, pl + j < n, j < n))
    print("[Z3] partition: arbitrary-length write bounds, stable append, and copy extents UNSAT")


def list_read(items, idx):
    # The final case is irrelevant on reachable reads; models check each
    # index separately. A value from a skipped branch never becomes output.
    r = items[-1]
    for i, item in enumerate(items[:-1]):
        r = z3.If(idx == i, item, r)
    return r


def list_write(items, idx, val, active=True):
    return [z3.If(z3.And(active, idx == i), val, old) for i, old in enumerate(items)]


def tagged(keys):
    # These loops compare ranks and only move whole records. Carry the key
    # and unique identity as one word. Four signed rank bits suffice for all
    # weak orderings of up to six inputs and a pivot (relabel by rank).
    return [z3.Concat(k, z3.BitVecVal(i, 3)) for i, k in enumerate(keys)]


def key(record):
    return z3.Extract(6, 3, record)


def tag(record):
    return z3.Extract(2, 0, record)


def stable_records(inputs, output, same_region):
    result = [z3.Or([wanted == got for got in output]) for wanted in inputs]
    for i in range(len(output)):
        for j in range(i + 1, len(output)):
            result.append(z3.Implies(same_region(i, j), z3.ULT(tag(output[i]), tag(output[j]))))
    return result


def count(v):
    return z3.BitVecVal(v, 8)


def symbolic_partition(arr, buf, size, goes_left):
    # The first pass has size=len; the peeling pass has size=n_left.
    # Execute both source-level stores before the pointer increments.
    pl = pr = count(0)
    safe = []
    n = len(arr)
    for i in range(n):
        active = z3.ULT(count(i), size)
        v = arr[i]
        take = goes_left(key(v))
        safe.append(z3.Implies(active, z3.And(z3.ULE(pl, i), z3.ULE(pr, i))))
        arr = list_write(arr, pl, v, active)
        buf = list_write(buf, pr, v, active)
        pl = z3.If(z3.And(active, take), pl + 1, pl)
        pr = z3.If(z3.And(active, z3.Not(take)), pr + 1, pr)
    for j in range(n):
        active = z3.ULT(count(j), pr)
        safe.append(z3.Implies(active, z3.ULT(pl + j, size)))
        arr = list_write(arr, pl + j, buf[j], active)
    return arr, buf, pl, pr, [*safe, pl + pr == size]


def prove_fluxsort_partition():
    prove_partition_geometry()
    for n in range(1, 6):
        inputs = tagged([z3.BitVec(f"k_{i}", 4) for i in range(n)])
        pivot = z3.BitVec("pivot", 4)
        buf = [z3.BitVec(f"scratch_{i}", 7) for i in range(n)]
        out, buf, left, _, ok = symbolic_partition(inputs, buf, count(n), lambda k: k <= pivot)
        ok.extend(stable_records(inputs, out, lambda i, j: z3.Or(z3.ULT(j, left), z3.ULE(left, i))))
        ok.extend([(key(out[i]) <= pivot) == z3.ULT(i, left) for i in range(n)])
        prove(f"partition exact stores and copy, N={n}", [], z3.And(ok))

        peeled, _, lt, _, ok = symbolic_partition(out, buf, left, lambda k: k < pivot)
        ok.extend(stable_records(inputs, peeled,
                                 lambda i, j: z3.Or(z3.ULT(j, lt), z3.ULE(left, i),
                                                   z3.And(z3.ULE(lt, i), z3.ULT(j, left)))))
        for i in range(n):
            k = key(peeled[i])
            ok.extend([(k < pivot) == z3.ULT(i, lt), (k > pivot) == z3.ULE(left, i),
                       z3.Implies(z3.ULE(left, i), peeled[i] == out[i])])
        prove(f"partition exact equal-peel stores and copy, N={n}", [], z3.And(ok))
    print("[Z3] partition: exact tagged replay N=1..5, regions, permutation and stability UNSAT")


def prove_merge_geometry():
    # All indices are element offsets. The real buffers are distinct objects,
    # arr has n1+n2 elements and scratch has at least min(n1,n2). Byte sizes
    # are considered separately from memory ownership.
    n1, n2, size, bytes_max = z3.Ints("n1 n2 size bytes_max")
    l, r, j = z3.Ints("l r j")
    take = z3.Bool("take")
    pieces = [n1 > 0, n2 > 0, size > 0, (n1 + n2) * size <= bytes_max]
    prove("merge: exact scratch memcpy sizes fit the caller's object", pieces,
          z3.And(n1 * size <= bytes_max, n2 * size <= bytes_max))
    for forward in (True, False):
        label = "forward" if forward else "backward"
        n = n1 + n2
        state = [0 < n1, 0 < n2, n1 <= n2 if forward else n1 > n2,
                 0 <= l, l <= n1, 0 <= r, r <= n2]
        li = l if forward else l - 1
        ri = r if forward else r - 1
        dst = l + r if forward else l + r - 1
        both = z3.And(l < n1, r < n2) if forward else z3.And(l > 0, r > 0)
        # `take` always means left; C uses !take_r in the forward loop.
        ln = l + z3.If(take, 1 if forward else -1, 0)
        rn = r + z3.If(take, 0, 1 if forward else -1)
        prove(f"merge {label}: reads, writes, no clobbered unread array cells",
              [*state, both],
              z3.And(0 <= li, li < n1, 0 <= ri, ri < n2, 0 <= dst, dst < n,
                     dst < n1 + ri if forward else dst > li,
                     0 <= ln, ln <= n1, 0 <= rn, rn <= n2,
                     ln + rn == l + r + (1 if forward else -1)))
        for side, old, new, cap, selected in (("left", l, ln, n1, take),
                                               ("right", r, rn, n2, z3.Not(take))):
            before = j < old if forward else j >= old
            after = j < new if forward else j >= new
            copied = z3.And(selected, j == (old if forward else old - 1))
            prove(f"merge {label}: each {side} tag consumed once", [*state, both, 0 <= j, j < cap],
                  z3.And(after == z3.Or(before, copied), z3.Not(z3.And(before, copied))))
        if forward:
            prove("merge forward: tail copy or in-place right suffix exactly fills output",
                  [*state, z3.Not(both)],
                  z3.And(z3.Implies(l < n1, z3.And(r == n2, l + r + n1 - l == n)),
                         z3.Implies(l == n1, l + r == n1 + r)))
        else:
            prove("merge backward: tail copy or in-place left prefix exactly fills output",
                  [*state, z3.Not(both)],
                  z3.And(z3.Implies(r > 0, z3.And(l == 0, l + r == r)),
                         z3.Implies(r == 0, l + r == l)))

        # Put a stable order on original records (key, original position).
        # Any candidate in a sorted input run cannot precede its front head
        # or follow its back head. On equality left tags precede right tags.
        kl, kr, il, ir, kw, iw = z3.Ints("kl kr il ir kw iw")
        head_l, head_r, witness = (kl, il), (kr, ir), (kw, iw)

        def le(a, b):
            return z3.Or(a[0] < b[0], z3.And(a[0] == b[0], a[1] <= b[1]))

        pick_l = kl <= kr if forward else kr < kl
        chosen = (z3.If(pick_l, kl, kr), z3.If(pick_l, il, ir))
        for head in (head_l, head_r):
            relation = le(head, witness) if forward else le(witness, head)
            result = le(chosen, witness) if forward else le(witness, chosen)
            prove(f"merge {label}: selected record is extremal among remaining records",
                  [il < ir, relation], result)
    print("[Z3] merge: arbitrary-run bounds, no clobber, consumption and stable head selection UNSAT")


def prove_branchless_merge():
    prove_merge_geometry()
    for n in range(2, 7):
        for n1 in range(1, n):
            n2 = n - n1
            inputs = tagged([z3.BitVec(f"k_{i}", 4) for i in range(n)])
            assumptions = [key(inputs[i]) <= key(inputs[i + 1])
                           for i in range(n - 1) if i + 1 != n1]
            # Account for the guard in _merge (empty runs are trivial).
            merge_needed = key(inputs[n1]) < key(inputs[n1 - 1])
            arr = list(inputs)
            ok = []
            if n1 <= n2:
                scratch = arr[:n1]
                pl, pr, dst = count(0), count(n1), count(0)
                for _ in range(n):
                    active = z3.And(merge_needed, z3.ULT(pl, n1), z3.ULT(pr, n))
                    vl = list_read(scratch, pl)
                    vr = list_read(arr, pr)
                    take_r = key(vr) < key(vl)
                    ok.append(z3.Implies(active, z3.ULT(dst, pr)))
                    arr = list_write(arr, dst, z3.If(take_r, vr, vl), active)
                    pl = z3.If(z3.And(active, z3.Not(take_r)), pl + 1, pl)
                    pr = z3.If(z3.And(active, take_r), pr + 1, pr)
                    dst = z3.If(active, dst + 1, dst)
                for j in range(n1):
                    active = z3.And(merge_needed, z3.UGE(j, pl))
                    idx = dst + (count(j) - pl)
                    ok.append(z3.Implies(active, z3.ULT(idx, n)))
                    arr = list_write(arr, idx, scratch[j], active)
            else:
                scratch = arr[n1:]
                il, ir, dst = count(n1), count(n2), count(n)
                for _ in range(n):
                    active = z3.And(merge_needed, il != 0, ir != 0)
                    vl = list_read(arr, il - 1)
                    vr = list_read(scratch, ir - 1)
                    take_l = key(vr) < key(vl)
                    ok.append(z3.Implies(active, z3.And(z3.ULT(dst - 1, n), z3.UGT(dst - 1, il - 1))))
                    arr = list_write(arr, dst - 1, z3.If(take_l, vl, vr), active)
                    il = z3.If(z3.And(active, take_l), il - 1, il)
                    ir = z3.If(z3.And(active, z3.Not(take_l)), ir - 1, ir)
                    dst = z3.If(active, dst - 1, dst)
                for j in range(n2):
                    arr = list_write(arr, count(j), scratch[j], z3.And(merge_needed, z3.ULT(j, ir)))
            ok.extend(key(arr[i]) <= key(arr[i + 1]) for i in range(n - 1))
            ok.extend(stable_records(inputs, arr, lambda i, j: key(arr[i]) == key(arr[j])))
            prove(f"merge exact tagged replay {n1}+{n2}", assumptions, z3.And(ok))
    print("[Z3] merge: exact tagged replay n1+n2<=6, bounds, sortedness, permutation and stability UNSAT")


def prove_inplace_cuts():
    n, lo, hi, x, middle, k = z3.Ints("n lo hi x middle k")
    m = lo + (hi - lo) / 2
    for upper in (False, True):
        def left_of_cut(item):
            return item <= k if upper else item < k

        goes_right = left_of_cut(middle)
        nlo = z3.If(goes_right, m + 1, lo)
        nhi = z3.If(goes_right, hi, m)
        name = "upper" if upper else "lower"
        base = [0 <= lo, lo < hi, hi <= n]
        prove(f"in-place merge {name}_bound: read valid, interval shrinks", base,
              z3.And(lo <= m, m < hi, lo <= nlo, nlo <= nhi, nhi <= hi,
                     nhi - nlo < hi - lo))
        j = z3.Int("j")
        prove(f"in-place merge {name}_bound: classify newly excluded keys",
              [*base, lo <= j, j < hi,
               z3.Implies(j <= m, x <= middle), z3.Implies(j >= m, x >= middle)],
              z3.And(z3.Implies(j < nlo, left_of_cut(x)),
                     z3.Implies(j >= nhi, z3.Not(left_of_cut(x)))))

    n1, n2, m1, m2 = z3.Ints("n1 n2 m1 m2")
    # The long-side split is interior (>24 combined, both nonempty).
    # The other cut can be either endpoint. Check actual two pieces remain
    # in the old range and both are strictly smaller than the parent.
    a = n1 - m1
    b = m2
    common = [n1 > 0, n2 > 0, n1 + n2 > 24, 0 <= m1, m1 <= n1, 0 <= m2, m2 <= n2]
    for first in (True, False):
        split = [n1 >= n2, m1 == n1 / 2] if first else [n1 < n2, m2 == n2 / 2]
        prove(f"in-place merge: rotation and smaller subranges {'left' if first else 'right'} split",
              [*common, *split],
              z3.And(0 <= m1, m1 + a + b <= n1 + n2,
                     0 < m1 + m2, m1 + m2 < n1 + n2,
                     0 < n1 + n2 - m1 - m2, n1 + n2 - m1 - m2 < n1 + n2))
    i = z3.Int("i")
    after_separate_reversals = z3.If(i < a, a - 1 - i, a + (a + b - 1 - i))
    after_combined_reverse = a + b - 1 - after_separate_reversals
    prove("in-place merge: three reversals rotate whole records and preserve both run orders",
          [a > 0, b > 0, 0 <= i, i < a + b],
          z3.And(0 <= after_combined_reverse, after_combined_reverse < a + b,
                 after_combined_reverse == z3.If(i < a, i + b, i - a)))
    # The lower-bound right prefix must be strictly below the left suffix;
    # the upper-bound left prefix includes equals. This verifies the tie
    # direction for arbitrary witnesses from the two new subproblems.
    l0, l1, r0, r1 = z3.Ints("l0 l1 r0 r1")
    prove("in-place merge: lower-bound cuts separate records stably",
          [l0 <= k, k <= l1, r0 < k, k <= r1], z3.And(l0 <= r1, r0 < l1))
    prove("in-place merge: upper-bound cuts separate records stably",
          [l0 <= k, k < l1, r0 <= k, k <= r1], z3.And(l0 <= r1, r0 < l1))
    print("[Z3] in-place merge: binary-search, rotation, shrink and stable cut obligations UNSAT")


def main():
    check_source_models()
    prove_node_power()
    prove_small_networks()
    prove_med3()
    prove_fluxsort_partition()
    prove_branchless_merge()
    prove_inplace_cuts()
    print(f"[Z3] {checks} obligations UNSAT (transition models; see docs/air-sort-validation.md)")


if __name__ == "__main__":
    main()
