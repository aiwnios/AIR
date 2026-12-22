#if __has_embed("../inputs/bytes.bin") != __STDC_EMBED_FOUND__
#error missing fixture
#endif
#if __has_embed("../inputs/bytes.bin" limit(0)) != __STDC_EMBED_EMPTY__
#error zero limit not empty
#endif
#if __has_embed("air-no-such-fixture.xyz") != __STDC_EMBED_NOT_FOUND__
#error impossible file
#endif
static_assert(1);
