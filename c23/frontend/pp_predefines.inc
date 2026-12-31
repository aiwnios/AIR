/* Install the target and language definitions in their historical order.
 * These definitions precede user -D/-U operations and forced includes. */
static void pp_install_predefines(PP *p) {
  const FeOptions *options = p->opt;
  static const char *const pre[] = {
    "__STDC__ 1", "__STDC_EMBED_NOT_FOUND__ 0", "__STDC_EMBED_FOUND__ 1",
    "__STDC_EMBED_EMPTY__ 2",
    /* ELF x86-64 uses bare external symbols.
                                     * glibc's C23 redirect asm names stringify
                                     * this macro before concatenating the name. */
    "__USER_LABEL_PREFIX__", "__CHAR_BIT__ 8", "__BITINT_MAXWIDTH__ 128",
    "__ATOMIC_RELAXED 0", "__ATOMIC_CONSUME 1", "__ATOMIC_ACQUIRE 2",
    "__ATOMIC_RELEASE 3", "__ATOMIC_ACQ_REL 4", "__ATOMIC_SEQ_CST 5",
    "__ORDER_LITTLE_ENDIAN__ 1234", "__ORDER_BIG_ENDIAN__ 4321",
    "__ORDER_PDP_ENDIAN__ 3412", "__INT_MAX__ 2147483647", "__SHRT_MAX__ 32767",
    "__SCHAR_MAX__ 127", "__LONG_LONG_MAX__ 9223372036854775807LL",
    "__SCHAR_WIDTH__ 8", "__SHRT_WIDTH__ 16", "__INT_WIDTH__ 32",
    "__LONG_LONG_WIDTH__ 64", "__SIZEOF_SHORT__ 2", "__SIZEOF_INT__ 4",
    "__SIZEOF_LONG_LONG__ 8", "__FLT_RADIX__ 2", "__FLT_MANT_DIG__ 24",
    "__DBL_MANT_DIG__ 53", "__FLT_DIG__ 6", "__DBL_DIG__ 15",
    "__FLT_MIN_EXP__ (-125)", "__DBL_MIN_EXP__ (-1021)", "__FLT_MAX_EXP__ 128",
    "__DBL_MAX_EXP__ 1024", "__FLT_MIN_10_EXP__ (-37)",
    "__DBL_MIN_10_EXP__ (-307)", "__FLT_MAX_10_EXP__ 38",
    "__DBL_MAX_10_EXP__ 308", "__FLT_MIN__ 0x1p-126F", "__DBL_MIN__ 0x1p-1022",
    "__FLT_MAX__ 0x1.fffffep127F", "__DBL_MAX__ 0x1.fffffffffffffp1023",
    "__FLT_EPSILON__ 0x1p-23F", "__DBL_EPSILON__ 0x1p-52",
    "__FLT_TRUE_MIN__ 0x1p-149F", "__DBL_TRUE_MIN__ 0x1p-1074",
    "__FLT_DECIMAL_DIG__ 9", "__DBL_DECIMAL_DIG__ 17", "__FLT_EVAL_METHOD__ 0",
    "__FLT_NORM_MAX__ __FLT_MAX__", "__FLT_HAS_DENORM__ 1",
    "__DBL_NORM_MAX__ __DBL_MAX__", "__DBL_HAS_DENORM__ 1",
    "__LDBL_NORM_MAX__ __LDBL_MAX__", "__LDBL_HAS_DENORM__ 1",
    "__LDBL_DENORM_MIN__ __LDBL_TRUE_MIN__", "__LDBL_HAS_INFINITY__ 1",
    "__LDBL_HAS_QUIET_NAN__ 1",
    /* Storage formats, not the Annex F execution contract. */
    "__FLT_IS_IEC_60559__ 1", "__DBL_IS_IEC_60559__ 1",
    "__LDBL_IS_IEC_60559__ 1", "__SIZEOF_FLOAT__ 4", "__SIZEOF_DOUBLE__ 8",
    "__INT8_TYPE__ signed char", "__UINT8_TYPE__ unsigned char",
    "__INT16_TYPE__ short", "__UINT16_TYPE__ unsigned short",
    "__INT32_TYPE__ int", "__UINT32_TYPE__ unsigned int",
    "__INT32_MAX__ 2147483647", "__UINT32_MAX__ 4294967295U",
#if defined(__ELF__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                    "__ELF__ 1",
#endif

                                    "__WINT_TYPE__ unsigned int",
    "__CHAR16_TYPE__ unsigned short", "__CHAR32_TYPE__ unsigned int",
#if defined(__linux__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                    "__linux__ 1", "__linux 1", "__unix__ 1",
    "__unix 1",
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                                    "__BYTE_ORDER__ __ORDER_LITTLE_ENDIAN__",
#endif
                                    NULL
  };
  for (size_t i = 0; pre[i]; ++i)
  from_string(p, pre[i]);
  static const char *const ldbl[][2] = {
    {"__LDBL_MANT_DIG__ 64", "__LDBL_MANT_DIG__ 53"},
    {"__LDBL_DIG__ 18", "__LDBL_DIG__ 15"},
    {
      "__LDBL_MIN_EXP__ (-16381)", "__LDBL_MIN_EXP__ (-1021)"
    },
    {"__LDBL_MAX_EXP__ 16384", "__LDBL_MAX_EXP__ 1024"},
    {
      "__LDBL_MIN_10_EXP__ (-4931)", "__LDBL_MIN_10_EXP__ (-307)"
    },
    {"__LDBL_MAX_10_EXP__ 4932", "__LDBL_MAX_10_EXP__ 308"},
    {"__LDBL_MIN__ 0x1p-16382L", "__LDBL_MIN__ 0x1p-1022L"},
    {
      "__LDBL_MAX__ 0xf.fffffffffffffffp16380L",
      "__LDBL_MAX__ 0x1.fffffffffffffp1023L"
    },
    {
      "__LDBL_EPSILON__ 0x1p-63L", "__LDBL_EPSILON__ 0x1p-52L"
    },
    {
      "__LDBL_TRUE_MIN__ 0x1p-16445L", "__LDBL_TRUE_MIN__ 0x1p-1074L"
    },
    {"__LDBL_DECIMAL_DIG__ 21", "__LDBL_DECIMAL_DIG__ 17"},
    {"__DECIMAL_DIG__ 21", "__DECIMAL_DIG__ 17"},
  };
  for (size_t j=0;j<sizeof ldbl/sizeof *ldbl;j++)
  from_string(p,ldbl[j][options->long_double_64]);
  if (options->long_double_64)from_string(p,"__LONG_DOUBLE_64__ 1");
  from_string(p,options->long_double_64?"__SIZEOF_LONG_DOUBLE__ 8":
                options->assembler_i386?"__SIZEOF_LONG_DOUBLE__ 12":"__SIZEOF_LONG_DOUBLE__ 16");
  if (options->assembler_i386) {
    static const char *const ilp32[] = {
      "__i386__ 1", "__i386 1", "__ILP32__ 1", "_ILP32 1",
      "__SIZEOF_POINTER__ 4", "__SIZEOF_LONG__ 4", "__LONG_WIDTH__ 32",
      "__LONG_MAX__ 2147483647L", "__SIZE_MAX__ 4294967295U",
      "__INT64_TYPE__ long long int", "__UINT64_TYPE__ long long unsigned int",
      "__INT64_MAX__ 9223372036854775807LL",
      "__UINT64_MAX__ 18446744073709551615ULL",
      "__INT_FAST64_TYPE__ __INT64_TYPE__",
      "__UINT_FAST64_TYPE__ __UINT64_TYPE__", "__INTMAX_TYPE__ long long int",
      "__UINTMAX_TYPE__ long long unsigned int", "__INTPTR_TYPE__ int",
      "__UINTPTR_TYPE__ unsigned int", "__PTRDIFF_TYPE__ int",
      "__PTRDIFF_MAX__ 2147483647", "__PTRDIFF_WIDTH__ 32",
      "__SIZE_TYPE__ unsigned int", "__SIZE_WIDTH__ 32", "__SIZEOF_SIZE_T__ 4",
      "__SIZEOF_PTRDIFF_T__ 4", "__INTPTR_WIDTH__ 32",
      "__INTPTR_MAX__ 2147483647", "__UINTPTR_MAX__ 4294967295U",
      "__FLT_EVAL_METHOD__ 2", NULL
    };
    for (size_t j=0;ilp32[j];j++)from_string(p,ilp32[j]);
    if (options->gnu)from_string(p,"i386 1");
    if (options->assembler_tune_i386)from_string(p,"__tune_i386__ 1");
  } else {
    if (options->target==FE_TARGET_AARCH64) {
      /* Cross-target AArch64 Linux LP64 ELF predefines; keep x86-64 and SSE
         macros absent so target headers select AArch64 paths. */
      static const char *const aarch64_abi[] = {
        "__aarch64__ 1", "__AARCH64EL__ 1", "__ARM_64BIT_STATE 1",
        "__ARM_ARCH 8", "__ARM_ARCH_ISA_A64 1", "__ARM_PCS_AAPCS64 1",
        "__LP64__ 1", "_LP64 1", "__SIZEOF_POINTER__ 8", "__SIZEOF_INT128__ 16",
        "__SIZEOF_LONG__ 8", "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L", "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__INT_FAST64_TYPE__ __INT64_TYPE__",
        "__UINT_FAST64_TYPE__ __UINT64_TYPE__", "__INTPTR_MAX__ __INT64_MAX__",
        "__UINTPTR_MAX__ __UINT64_MAX__", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L", NULL
      };
      for (size_t j=0;aarch64_abi[j];j++)from_string(p,aarch64_abi[j]);
    } else if (options->target==FE_TARGET_RV64) {
      /* Cross-target RV64GC Linux LP64D ELF predefines; keep x86-64, SSE,
         and AArch64 macros absent so glibc/target headers select RV64 LP64D. */
      static const char *const rv64_abi[] = {
        "__riscv 1", "__riscv_xlen 64", "__riscv_flen 64",
        "__riscv_float_abi_double 1", "__riscv_cmodel_medany 1",
        "__riscv_arch_test 1", "__riscv_i 2001000", "__riscv_m 2000000",
        "__riscv_mul 1", "__riscv_div 1", "__riscv_muldiv 1",
        "__riscv_a 2001000", "__riscv_atomic 1", "__riscv_f 2002000",
        "__riscv_fdiv 1", "__riscv_fsqrt 1", "__riscv_d 2002000",
        "__riscv_c 2000000", "__riscv_compressed 1", "__LP64__ 1", "_LP64 1",
        "__SIZEOF_POINTER__ 8", "__SIZEOF_INT128__ 16", "__SIZEOF_LONG__ 8",
        "__LONG_WIDTH__ 64", "__LONG_MAX__ 9223372036854775807L",
        "__INT64_TYPE__ long int", "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__INT_FAST64_TYPE__ __INT64_TYPE__",
        "__UINT_FAST64_TYPE__ __UINT64_TYPE__", "__INTPTR_MAX__ __INT64_MAX__",
        "__UINTPTR_MAX__ __UINT64_MAX__", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L", NULL
      };
      for (size_t j=0;rv64_abi[j];j++)from_string(p,rv64_abi[j]);
    } else if (options->target==FE_TARGET_S390X) {
      /* Linux s390x ELF is big-endian LP64. */
      static const char *const s390x_abi[] = {
        "__s390x__ 1", "__s390__ 1", "__BIG_ENDIAN__ 1", "__BYTE_ORDER__ 4321",
        "__LP64__ 1", "_LP64 1", "__SIZEOF_POINTER__ 8", "__SIZEOF_INT128__ 16",
        "__SIZEOF_LONG__ 8", "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L", "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L", NULL
      };
      for (size_t j=0;s390x_abi[j];j++)from_string(p,s390x_abi[j]);
    } else if (options->target==FE_TARGET_E2K) {
      /* Elbrus E2K Linux is little-endian LP64 with native windowed ABI. */
      static const char *const e2k_abi[] = {
        "__e2k__ 1", "__elbrus__ 1", "__LITTLE_ENDIAN__ 1",
        "__BYTE_ORDER__ 1234", "__LP64__ 1", "_LP64 1", "__SIZEOF_POINTER__ 8",
        "__SIZEOF_LONG__ 8", "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L", "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L", NULL
      };
      for (size_t j=0;e2k_abi[j];j++)from_string(p,e2k_abi[j]);
    } else if (options->target==FE_TARGET_AIRBC) {
      /* Portable 64-bit AIR bytecode target. */
      static const char *const airbc_abi[] = {
        "__AIRBC__ 1", "__LP64__ 1", "_LP64 1", "__SIZEOF_POINTER__ 8",
        "__SIZEOF_LONG__ 8", "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L", "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L", NULL
      };
      for (size_t j=0;airbc_abi[j];j++)from_string(p,airbc_abi[j]);
    } else if (options->target==FE_TARGET_WASM32) {
      /* WASI WebAssembly 32-bit ILP32 target. */
      static const char *const wasm32_abi[] = {
        "__wasm__ 1", "__wasm32__ 1", "__wasi__ 1", "__LITTLE_ENDIAN__ 1",
        "__BYTE_ORDER__ 1234", "__ILP32__ 1", "_ILP32 1",
        "__SIZEOF_POINTER__ 4", "__SIZEOF_LONG__ 4", "__LONG_WIDTH__ 32",
        "__LONG_MAX__ 2147483647L", "__SIZE_MAX__ 4294967295U",
        "__INT64_TYPE__ long long int",
        "__UINT64_TYPE__ long long unsigned int", "__PTRDIFF_TYPE__ int",
        "__SIZE_TYPE__ unsigned int", "__INTPTR_TYPE__ int",
        "__UINTPTR_TYPE__ unsigned int", "__INTMAX_TYPE__ long long int",
        "__UINTMAX_TYPE__ long long unsigned int", NULL
      };
      for (size_t j=0;wasm32_abi[j];j++)from_string(p,wasm32_abi[j]);
    } else if (options->target==FE_TARGET_WASM64) {
      /* WASI WebAssembly 64-bit LP64 target (Memory64). */
      static const char *const wasm64_abi[] = {
        "__wasm__ 1", "__wasm64__ 1", "__wasi__ 1", "__LITTLE_ENDIAN__ 1",
        "__BYTE_ORDER__ 1234", "__LP64__ 1", "_LP64 1", "__SIZEOF_POINTER__ 8",
        "__SIZEOF_LONG__ 8", "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L", "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L", NULL
      };
      for (size_t j=0;wasm64_abi[j];j++)from_string(p,wasm64_abi[j]);
    } else {
      static const char *const native_abi[] = {
#if defined(__x86_64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                      "__x86_64__ 1", "__amd64__ 1",
        "__x86_64 1", "__amd64 1", "__GCC_ASM_FLAG_OUTPUTS__ 1", "__SEG_FS 1",
        "__SEG_GS 1",
#elif defined(__aarch64__)
                                      "__aarch64__ 1",
#endif
#if defined(__LP64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
                                      "__LP64__ 1", "_LP64 1",
        "__SIZEOF_POINTER__ 8", "__SIZEOF_INT128__ 16", "__SIZEOF_LONG__ 8",
        "__SIZEOF_SIZE_T__ 8", "__SIZE_WIDTH__ 64", "__SIZEOF_PTRDIFF_T__ 8",
        "__PTRDIFF_WIDTH__ 64", "__INTPTR_WIDTH__ 64", "__INTMAX_WIDTH__ 64",
        "__BIGGEST_ALIGNMENT__ 16", "__FINITE_MATH_ONLY__ 0",
        "__FLOAT_WORD_ORDER__ __ORDER_LITTLE_ENDIAN__", "__LONG_WIDTH__ 64",
        "__LONG_MAX__ 9223372036854775807L", "__INT64_TYPE__ long int",
        "__UINT64_TYPE__ long unsigned int",
        "__INT64_MAX__ 9223372036854775807L",
        "__UINT64_MAX__ 18446744073709551615UL",
        "__INT_FAST64_TYPE__ __INT64_TYPE__",
        "__UINT_FAST64_TYPE__ __UINT64_TYPE__", "__INTPTR_MAX__ __INT64_MAX__",
        "__UINTPTR_MAX__ __UINT64_MAX__", "__PTRDIFF_TYPE__ long int",
        "__SIZE_TYPE__ long unsigned int", "__INTPTR_TYPE__ long int",
        "__UINTPTR_TYPE__ long unsigned int", "__INTMAX_TYPE__ long int",
        "__UINTMAX_TYPE__ long unsigned int",
        "__SIZE_MAX__ 18446744073709551615UL",
        "__PTRDIFF_MAX__ 9223372036854775807L",
#endif
        NULL
      };
      for (size_t j=0;native_abi[j];j++)from_string(p,native_abi[j]);
    }
#if (defined(__x86_64__) && defined(__LP64__)) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
    /* GCC-compatible x86-64 LP64 stdint implementation types. */
    static const char *const native_int_subtypes[] = {
      "__INT8_MAX__ 127", "__UINT8_MAX__ 255", "__INT16_MAX__ 32767",
      "__UINT16_MAX__ 65535", "__INT_LEAST8_TYPE__ __INT8_TYPE__",
      "__INT_LEAST8_MAX__ __INT8_MAX__", "__UINT_LEAST8_TYPE__ __UINT8_TYPE__",
      "__UINT_LEAST8_MAX__ __UINT8_MAX__", "__INT_LEAST8_WIDTH__ 8",
      "__INT_LEAST16_TYPE__ __INT16_TYPE__",
      "__INT_LEAST16_MAX__ __INT16_MAX__",
      "__UINT_LEAST16_TYPE__ __UINT16_TYPE__",
      "__UINT_LEAST16_MAX__ __UINT16_MAX__", "__INT_LEAST16_WIDTH__ 16",
      "__INT_LEAST32_TYPE__ __INT32_TYPE__",
      "__INT_LEAST32_MAX__ __INT32_MAX__",
      "__UINT_LEAST32_TYPE__ __UINT32_TYPE__",
      "__UINT_LEAST32_MAX__ __UINT32_MAX__", "__INT_LEAST32_WIDTH__ 32",
      "__INT_LEAST64_TYPE__ __INT64_TYPE__",
      "__INT_LEAST64_MAX__ __INT64_MAX__",
      "__UINT_LEAST64_TYPE__ __UINT64_TYPE__",
      "__UINT_LEAST64_MAX__ __UINT64_MAX__", "__INT_LEAST64_WIDTH__ 64",
      "__INT_FAST8_TYPE__ __INT8_TYPE__", "__INT_FAST8_MAX__ __INT8_MAX__",
      "__UINT_FAST8_TYPE__ __UINT8_TYPE__", "__UINT_FAST8_MAX__ __UINT8_MAX__",
      "__INT_FAST8_WIDTH__ 8", "__INT_FAST16_TYPE__ __INT64_TYPE__",
      "__INT_FAST16_MAX__ __INT64_MAX__",
      "__UINT_FAST16_TYPE__ __UINT64_TYPE__",
      "__UINT_FAST16_MAX__ __UINT64_MAX__", "__INT_FAST16_WIDTH__ 64",
      "__INT_FAST32_TYPE__ __INT64_TYPE__", "__INT_FAST32_MAX__ __INT64_MAX__",
      "__UINT_FAST32_TYPE__ __UINT64_TYPE__",
      "__UINT_FAST32_MAX__ __UINT64_MAX__", "__INT_FAST32_WIDTH__ 64",
      "__INT_FAST64_MAX__ __INT64_MAX__", "__UINT_FAST64_MAX__ __UINT64_MAX__",
      "__INT_FAST64_WIDTH__ 64", NULL
    };
    for (size_t j=0;native_int_subtypes[j];j++)from_string(p,native_int_subtypes[j]);
#endif
  }
  if (options->c23) {
    from_string(p, "__STDC_VERSION__ 202311L");
    from_string(p, "__CHAR8_TYPE__ unsigned char");
    from_string(p, "__STDC_UTF_16__ 1");
    from_string(p, "__STDC_UTF_32__ 1");
  }
  from_string(p, options->hosted ? "__STDC_HOSTED__ 1" : "__STDC_HOSTED__ 0");
  if (!options->gnu)
  from_string(p, "__STRICT_ANSI__ 1");
  /* Provide a baseline __GNUC__ identity unless explicitly disabled with
     -fgnuc-version=0. Without __GNUC__, glibc's <sys/cdefs.h> defines
     __attribute__(xyz) away to nothing, breaking packed/aligned/cleanup
     declarations after standard headers. GNU 4.2.1 (Clang's compatibility profile) exposes visibility
     attributes, quiet floating comparison builtins and the fixed-width
     signbit spellings, and permits glibc's wide vector storage declarations.
     Do not claim later GCC's additional builtins. */
  unsigned gnuc_major = options->gnuc_custom ? options->gnuc_version[0] : 4;
  unsigned gnuc_minor = options->gnuc_custom ? options->gnuc_version[1] : 2;
  unsigned gnuc_patch = options->gnuc_custom ? options->gnuc_version[2] : 1;
  /* GNU-compatible headers and CPython concatenate this compiler identity. */
  from_string(p, "__VERSION__ \"AIRcc 0.2\"");
  if (gnuc_major) {
    char buf[48];
    snprintf(buf, sizeof buf, "__GNUC__ %u", gnuc_major);
    from_string(p, buf);
    snprintf(buf, sizeof buf, "__GNUC_MINOR__ %u", gnuc_minor);
    from_string(p, buf);
    snprintf(buf, sizeof buf, "__GNUC_PATCHLEVEL__ %u", gnuc_patch);
    from_string(p, buf);
  }
#if defined(__x86_64__) || defined(AIR_C23_TARGET_X86_64_LINUX_ELF)
  if (!options->no_sse&&!options->assembler_i386&&options->target==FE_TARGET_X86_64) {
    from_string(p, "__SSE__ 1");
    if (!options->no_sse2) from_string(p, "__SSE2__ 1");
#  define FE_X86_FEATURE(key, spelling, parent) if(options->x64_subfeatures&(1u<<FE_XF_##key)) from_string(p,"__" #key "__ 1");
#  include "../x86_extra_features.def"
#  undef FE_X86_FEATURE

    /* A -march macro is only advertised while the matching permission bit
       is still enabled; a later -mno-fma/-mno-bmi/-mno-bmi2 wins. */
    if (options->march_fma && (options->x64_isa & FE_X64_FMA))
    from_string(p, "__FMA__ 1");
    if (options->march_bmi && (options->x64_isa & FE_X64_BMI))
    from_string(p, "__BMI__ 1");
    if (options->march_bmi2 && (options->x64_isa & FE_X64_BMI2))
    from_string(p, "__BMI2__ 1");

  }
#endif
  if (options->short_wchar) {
    from_string(p, "__WCHAR_TYPE__ unsigned short");
    from_string(p, "__WCHAR_WIDTH__ 16");
    from_string(p, "__WCHAR_MAX__ 65535");
    from_string(p, "__WCHAR_MIN__ 0");
    from_string(p, "__WCHAR_UNSIGNED__ 1");
    from_string(p, "__SIZEOF_WCHAR_T__ 2");
  } else if (options->target == FE_TARGET_AARCH64) {
    from_string(p, "__WCHAR_TYPE__ unsigned int");
    from_string(p, "__WCHAR_WIDTH__ 32");
    from_string(p, "__WCHAR_MAX__ 4294967295U");
    from_string(p, "__WCHAR_MIN__ 0U");
    from_string(p, "__WCHAR_UNSIGNED__ 1");
    from_string(p, "__SIZEOF_WCHAR_T__ 4");
  } else {
    from_string(p, "__WCHAR_TYPE__ int");
    from_string(p, "__WCHAR_WIDTH__ 32");
    from_string(p, "__WCHAR_MAX__ 2147483647");
    from_string(p, "__WCHAR_MIN__ (-__WCHAR_MAX__ - 1)");
    from_string(p, "__SIZEOF_WCHAR_T__ 4");
  }
  from_string(p, "__DATE__");
  from_string(p, "__TIME__");
  p->date_macro = find_macro(p, "__DATE__");
  p->time_macro = find_macro(p, "__TIME__");
  from_string(p, "__TIMESTAMP__");
  p->timestamp_macro = find_macro(p, "__TIMESTAMP__");
  p->x64_xf = options->x64_subfeatures;
  set_x64_isa(p,options->x64_isa);
}

static void pp_apply_command_line_macros(PP *p) {
  FeOptions *options = p->opt;
  /* Target predefines come before the user's interleaved -D/-U list. */
  for (size_t pass = 0; pass < 2; ++pass) {
    Strs *ops = pass ? &options->cli_macros : &options->defines;
    for (size_t i = 0; i < ops->len; ++i) {
      bool undef = pass && ops->data[i++][0] == 'U';
      const char *s = ops->data[i];
      if (!strncmp(s, "defined", 7) && (s[7] == '(' || s[7] == '=' || s[7] == 0)) {
        fe_semantic_error((SrcLoc){"<command-line>", 1, 1}, "'defined' cannot be used as a macro name");
        continue;
      }
      if (undef) {
        remove_macro(p, s);
      } else {
        const char *eq = strchr(s, '=');
        from_string(p, eq ? join(join(fe_spell_save(s, (size_t)(eq-s)), " "), eq+1)
                          : join(s, " 1"));
      }
    }
  }
}
