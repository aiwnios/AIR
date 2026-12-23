# Interleave and narrow loop shapes

The counted-loop vectorizer matches unit-stride addresses
`base + i*width`. Two common SIMD idioms fall outside that shape today.
This note records their recognition criteria so a later increment can add
them without weakening the alias or dependence proofs.

## Interleave (punpck)

Source shape:

    for (i = 0; i < n; i++) {
      dst[2*i]     = a[i];
      dst[2*i + 1] = b[i];
    }

- `a` and `b` are unit-stride reads of width `w`.
- `dst` is a unit-stride write with stride `2*w`; the two stores are at
  `dst + 2*i*w` and `dst + 2*i*w + w`.
- Legality needs `dst` disjoint from both sources over `n*2*w` bytes, or an
  exact in-place relation. Partial overlap is a cross-iteration dependence
  because iteration `i` writes bytes iteration `i+1` may read.
- Vector form: load `a` and `b` chunks, `punpckl`/`punpckh` per width, two
  16-byte stores. The chunk step is `16/w` elements.
- A 32-byte AVX2 form uses `vpunpck` but its lane-local behaviour produces
  the wrong global order across the 128-bit halves; it needs a `vperm2i128`
  or `vpermq` fixup. That is why 128-bit is the first target.

## Narrow (packs)

Source shape:

    for (i = 0; i < n; i++)
      dst8[i] = (uint8_t)src16[i];   /* or int8 from int16 */

- Read width `2`, write width `1`: mixed widths are rejected by the
  current matcher, which requires every memory operand to share one width.
- Unsigned narrowing is `packuswb`, signed is `packsswb`; both interleave
  two source registers, so two input chunks produce one output chunk and
  the loop step is `16` input elements per output block.
- Saturation differs from a C cast (which truncates), so the matcher must
  require a `& 0xff` / `& 0x7f` range proof, or use a truncating shuffle
  (`pshufb`) instead of a saturating pack.
- Legality: `dst` disjoint from `src` over `n` bytes, or exact in-place with
  `dst <= src` (narrowing never grows the range).

## Status

Neither shape is implemented. Both need a new AIR vector op and a
mixed-width or strided address matcher; the existing counted-loop pass
keeps rejecting them and falling back to the scalar loop, so behaviour is
unchanged.
