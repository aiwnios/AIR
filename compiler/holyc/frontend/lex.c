#include "aiwn_asm.h"
#include "aiwn_except.h"
#include "runtime/fs/aiwn_fs.h"
#include "aiwn_lexparser.h"
#include "aiwn_mem.h"
#include "air/lex.h"
#include "lex_operators.h"

static const unsigned seed_pair_token[AIWN_PAIR_COUNT]={
#define AIWN_LEX_PAIR(row, first, second, name, seed, guest) [AIWN_PAIR_##name]=seed,
#include "lex_operators.def"
#undef AIWN_LEX_PAIR
};
/* Older external AIR trees need not provide this opt-in helper. */
#if defined(AIR_EXPERIMENTAL_SHARED_LEX_SPAN) && AIR_EXPERIMENTAL_SHARED_LEX_SPAN
#include "air/lex_class_span.h"
#endif
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
/* Carried in unused upper bits of CLexer.flags so aiwn_lexparser.h stays
 * unchanged; parser.c clears the matching bit when emitting the literal. */
#define LEXF_POSIT32 (INT64_C(1) << 16)
#define LEXF_POSIT64 (INT64_C(1) << 17)
char *LexSrcLink(CLexer *lex, void *task) {
  char buf[STR_LEN];
  if (!lex->file)
    return NULL;
  snprintf(buf, sizeof buf, "%s:%lld:%lld", lex->file->filename,
           (long long)(lex->file->ln + 1), (long long)(lex->file->col + 1));
  return A_STRDUP(buf, task);
}

int64_t LexAdvChr(CLexer *lex) {
  //
  // We want to simulate going back a charactor some times. Say we get a '.'
  // It could mean a '.',a '...' or maybe even a TK_F64.so if one of these
  // fails, we can go back in time and check the next item
  //
  if (lex->flags & LEXF_USE_LAST_CHAR) {
    lex->flags &= ~LEXF_USE_LAST_CHAR;
    return lex->cur_char;
  }
enter:;
  CLexFile *file = lex->file, *last;
  int64_t ret;
  if (!lex->file)
    return lex->cur_char = 0;
  // We terminate the silly sauces with 0 as per ASCII nul character
  if ((ret = (unsigned char)lex->file->text[lex->file->pos]) != 0) {
    lex->file->pos++;
    if (ret == 5 || ret == '\r') // TempleOS cursor charactor
      goto enter;
    if (ret == '\n') {
      lex->file->ln++, lex->file->col = 0;
    } else
      lex->file->col++;
    return lex->cur_char = ret;
  } else {
    // Free all the assets of the previous file
    last = file->last;
    A_FREE(file->text);
    A_FREE(file->dir);
    A_FREE(file->filename);
    A_FREE(file);
    //
    // last points to the last file we were in
    // /*Contexts if file.HC */
    // #include "a.HC" // lex->file->next is NULL
    //
    // /*Contexts of a.HC*/
    // "I like toads"; // lex->file->next is "file.HC"'s CLexFile
    lex->file = last;
    goto enter;
  }
}
static void LexErr(CLexer *lex, char *fmt, ...) {
  va_list lst;
  char buffer[STR_LEN];
  va_start(lst, fmt);
  vsnprintf(buffer, sizeof buffer, fmt, lst);
  va_end(lst);
  if (lex->file) {
    fprintf(AIWNIOS_OSTREAM, "ERR %s:%lld:%lld %s", lex->file->filename,
            (long long)(lex->file->ln + 1), (long long)(lex->file->col + 1),
            buffer);
  } else {
    fprintf(AIWNIOS_OSTREAM, "ERR ???:?:? %s", buffer);
  }
  throw(*(int64_t *)"Lex\0\0\0\0\0");
}

static void LexWarn(CLexer *lex, char *fmt, ...) {
  va_list lst;
  char buffer[STR_LEN];
  va_start(lst, fmt);
  vsnprintf(buffer, sizeof buffer, fmt, lst);
  va_end(lst);
  if (lex->file) {
    fprintf(AIWNIOS_OSTREAM, "WARN %s:%lld:%lld %s\n", lex->file->filename,
            (long long)(lex->file->ln + 1), (long long)(lex->file->col + 1),
            buffer);
  } else {
    fprintf(AIWNIOS_OSTREAM, "WARN ???:?:? %s\n", buffer);
  }
}

static int64_t __IsCondDirective(const char *str) {
  static const char *const directives[] = {"if", "ifaot", "ifjit", "ifdef",
                                           "ifndef"};
  for (int i = 0; i != 5; i++)
    if (!strcmp(directives[i], str))
      return 1;
  return 0;
}

static int64_t LexSkipTillNewLine(CLexer *lex) {
  int64_t chr;
  while ((chr = LexAdvChr(lex)) != 0) {
    if (chr == ERR)
      return ERR;
    if (chr == '\n')
      return 0;
  }
  return 0;
}

static int64_t LexSkipMultlineComment(CLexer *lex) {
  int64_t chr;
  while ((chr = LexAdvChr(lex)) != 0) {
    if (chr == ERR)
      return ERR;
    else if (chr == '*') {
      if ('/' == LexAdvChr(lex))
        return 0;
      else
        lex->flags |= LEXF_USE_LAST_CHAR;
    } else if (chr == '/') {
      if ('*' == LexAdvChr(lex)) {
        if (ERR == LexSkipMultlineComment(lex))
          return ERR;
      } else
        lex->flags |= LEXF_USE_LAST_CHAR;
    }
  }
  LexErr(lex, "Expected end of multi-line comment");
  return ERR;
}

static int64_t LexString(CLexer *lex, int64_t till) {
  int64_t idx, chr1, hex;
  for (idx = 0;;) {
    switch (chr1 = LexAdvChr(lex)) {
    case 0:
      LexErr(lex, "Unterminated string literal.");
      return ERR;
    case '\\':
      switch (chr1 = LexAdvChr(lex)) {
        break;
      case 'd':
        chr1 = '$';
        goto ins;
        break;
      case 'n':
        chr1 = '\n';
        goto ins;
        break;
      case '0':
        chr1 = '\0';
        goto ins;
        break;
      case 't':
        chr1 = '\t';
        goto ins;
        break;
      case 'r':
        chr1 = '\r';
        goto ins;
        break;
      case '\\':
        chr1 = '\\';
        goto ins;
        break;
      case '\'':
        chr1 = '\'';
        goto ins;
        break;
      case '\"':
        chr1 = '"';
        goto ins;
        break;
      case 'x':
        hex = 0;
        while (isxdigit(chr1 = LexAdvChr(lex))) {
          hex *= 16;
          switch (chr1) {
          case '0' ... '9':
            hex += chr1 - '0';
            break;
          case 'A' ... 'F':
            hex += chr1 - 'A' + 10;
            break;
          case 'a' ... 'f':
            hex += chr1 - 'a' + 10;
            break;
          }
        }
        lex->flags |= LEXF_USE_LAST_CHAR;
        chr1 = hex;
        goto ins;
        break;
      default:
        LexWarn(lex, "Invalid escape charactor '%c'.", chr1);
        goto ins;
      }
      break;
    default:
    ins:
      if (idx + 1 >= STR_LEN) {
        LexErr(lex, "String exceedes STR_LEN chars.");
        return ERR;
      }
      lex->string[idx++] = chr1;
      break;
    case '\'':
    case '"':
      if (till == chr1)
        goto fin;
      goto ins;
    }
  }
fin:
  lex->str_len = idx;
  lex->string[idx++] = 0;
  return 0;
}

static int64_t LexInt(CLexer *lex, int64_t base) {
  int64_t chr1;
  uint64_t ret = 0;
  int64_t digit;
  while ((chr1 = LexAdvChr(lex)) != 0) {
    switch (chr1) {
      break;
    case '0' ... '9':
      digit = chr1 - '0';
      break;
    case 'A' ... 'F':
      digit = chr1 - 'A' + 10;
      break;
    case 'a' ... 'f':
      digit = chr1 - 'a' + 10;
      break;
    default:
    ret:
      //
      // We consumed the current charactor,which may not be useful now,
      // but it may be useful latter.
      //
      lex->flags |= LEXF_USE_LAST_CHAR;
      return (int64_t)ret;
    }
    if (digit >= base) {
      goto ret;
    }
    // This when repeated "add"s an empty digit,as each digit is a multipl of
    // base
    ret = ret * (uint64_t)base + (uint64_t)digit;
  }
  return (int64_t)ret;
}
/* The current dot belongs to an ellipsis, not a decimal fraction. */
static bool LexEndsAtEllipsis(const CLexer *lex) {
  return lex->file && lex->file->text[lex->file->pos] == '.' &&
         lex->file->text[lex->file->pos + 1] == '.';
}

/* The shared lexical core owns the CP437 identifier alphabet. */
static inline int LexIdentCont(int64_t c) {
  return c >= 0 && c < 256 &&
         air_lex_ident_cont(AIR_LEX_DIALECT_HOLYC, (unsigned char)c, 0);
}

/* Multi-byte punctuation consumed in one step by the shared longest-match
 * rule. Single characters keep their existing switch paths. */
static int64_t LexMultiPunct(const char *s, size_t n) {
  if (n == 3) {
    if (!memcmp(s, "...", 3))
      return TK_DOT_DOT_DOT;
    if (!memcmp(s, "<<=", 3))
      return TK_LSH_EQ;
    if (!memcmp(s, ">>=", 3))
      return TK_RSH_EQ;
    return 0;
  }
  if (n != 2)
    return 0;
  switch (s[0]) {
  case '+': return s[1] == '+' ? TK_INC_INC : TK_ADD_EQ;
  case '-': return s[1] == '-' ? TK_DEC_DEC : s[1] == '>' ? TK_ARROW : TK_SUB_EQ;
  case '&': return s[1] == '&' ? TK_AND_AND : TK_AND_EQ;
  case '|': return s[1] == '|' ? TK_OR_OR : TK_OR_EQ;
  case '^': return s[1] == '^' ? TK_XOR_XOR : TK_XOR_EQ;
  case '=': return TK_EQ_EQ;
  case '!': return TK_NE;
  case '<': return s[1] == '=' ? TK_LE : TK_LSH;
  case '>': return s[1] == '=' ? TK_GE : TK_RSH;
  case '*': return TK_MUL_EQ;
  case '/': return TK_DIV_EQ;
  case '%': return TK_MOD_EQ;
  }
  return 0;
}

static int64_t LexRaw(CLexer *lex) {
re_enter:;
  lex->cur_kw_valid = 0;
  // Fast inline skip for spaces/tabs/newlines when no put-back char is pending.
  if (__builtin_expect(!(lex->flags & (LEXF_USE_LAST_CHAR | LEXF_UNTIL_NEWLINE)) && lex->file, 1)) {
    CLexFile *fl = lex->file;
    const unsigned char *text = (const unsigned char *)fl->text;
    int64_t pos = fl->pos;
    unsigned char c;
    for (;;) {
      c = text[pos];
      if (c == ' ' || c == '\t' || c == 0x1f) {
        pos++;
        fl->col++;
      } else if (c == '\n') {
        pos++;
        fl->ln++;
        fl->col = 0;
      } else if (c == 5 || c == '\r') {
        pos++;
      } else {
        break;
      }
    }
    fl->pos = pos;
  }
  if (__builtin_expect(lex->file && !(lex->flags & LEXF_USE_LAST_CHAR), 1)) {
    AirLexConfig cfg = {.dialect = AIR_LEX_DIALECT_HOLYC};
    AirLexToken tk;
    air_lex_scan(lex->file->text + lex->file->pos, &cfg, &tk);
    if (tk.kind == AIR_LEX_PUNCT && tk.len > 1) {
      int64_t code = LexMultiPunct(tk.start, tk.len);
      if (code) {
        lex->file->pos += (int64_t)tk.len;
        lex->file->col += (int64_t)tk.len;
        return lex->cur_tok = code;
      }
    }
  }
  int64_t chr1 = LexAdvChr(lex), chr2;
  int64_t base = 10, integer = 0, decimal = 0, exponet = 0,
          zeros = 0, idx = 0, old_flags, in_else = 0;
  FILE *f;
  char macro_name[STR_LEN];
  CHashDefineStr *define;
  CLexFile *new_file, *actual_file;
  char *dir;
  // HolyC identifiers are CP437, so bytes 0x80..0xFF are valid name
  // characters (pi is 0xE8 in the checked-in KernelA.HH).  LexAdvChr
  // sign-extends a signed char, hence the cast before the range test.
  switch (chr1) {
  case '`':
    return lex->cur_tok = '`';
    break;
  case ';':
    return lex->cur_tok = ';';
    break;
  case ':':
    return lex->cur_tok = ':';
    break;
  case ',':
    return lex->cur_tok = ',';
    break;
  case '\n':
    if (lex->flags & LEXF_UNTIL_NEWLINE) {
      lex->flags &= ~LEXF_UNTIL_NEWLINE;
      return lex->cur_tok = '\n';
    }
  case 0x1f /*^_*/:
  case ' ':
  case '\t':
    goto re_enter;
    break;
  case '0' ... '9':
    if (chr1 == '0') {
      chr2 = LexAdvChr(lex);
      switch (chr2) {
        break;
      case 'x':
      case 'X':
        chr1 = LexAdvChr(lex);
        base = 16;
        lex->flags |= LEXF_USE_LAST_CHAR;
        break;
      case 'b':
        chr1 = LexAdvChr(lex);
        base = 2;
        lex->flags |= LEXF_USE_LAST_CHAR;
        break;
      case '0' ... '9':
        lex->flags |= LEXF_USE_LAST_CHAR;
        break;
      default:;
        lex->flags |= LEXF_USE_LAST_CHAR;
        // LexErr(lex,"Unexpected charactor after '0'.");
        // return lex->cur_tok=ERR;
      }
      integer = LexInt(lex, base);
      if (integer == ERR && (lex->flags & LEXF_ERROR))
        return lex->cur_tok = ERR;
      switch (LexAdvChr(lex)) {
        break;
      case 'E':
      case 'e':
        decimal = 0;
        if (base != 10) {
          LexErr(lex, "Expected a base 10 number for floating points.");
          return lex->cur_tok = ERR;
        }
      exponet:
        exponet = 0;
        base = 1; // This holds the multipler for the exponet
        if ('+' == (chr1 = LexAdvChr(lex))) {
        } else if ('-' == chr1) {
          base = -1;
        } else if (isdigit(chr1))
          lex->flags |= LEXF_USE_LAST_CHAR;
        exponet = LexInt(lex, 10);
        exponet *= base;
        lex->flags |= LEXF_USE_LAST_CHAR;
        if (integer == ERR && (lex->flags & LEXF_ERROR)) {
          LexErr(lex, "Expected an exponet.");
          return lex->cur_tok = ERR;
        }
      fin_f64:
        if (decimal) {
          lex->flt =
              integer + decimal * pow(10, -zeros - 1 - floor(log10(decimal)));
        } else
          lex->flt = integer;
        lex->flt *= pow(10, exponet);
        if (lex->cur_char == 'p' || lex->cur_char == 'P') {
          lex->flags &= ~LEXF_USE_LAST_CHAR;
          int64_t pch1 = LexAdvChr(lex), pch2 = LexAdvChr(lex);
          if (pch1 == '3' && pch2 == '2')
            lex->flags |= LEXF_POSIT32;
          else if (pch1 == '6' && pch2 == '4')
            lex->flags |= LEXF_POSIT64;
          else {
            LexErr(lex, "Invalid posit suffix.");
            return lex->cur_tok = ERR;
          }
        }
        return lex->cur_tok = TK_F64;
        break;
      case '.':
        if (LexEndsAtEllipsis(lex)) {
          lex->flags |= LEXF_USE_LAST_CHAR;
          lex->integer = integer;
          return lex->cur_tok = TK_I64;
        }
      decimal_chk:
        switch (chr1 = LexAdvChr(lex)) {
          break;
        case '0':
          zeros++;
          goto decimal_chk;
          break;
        case '1' ... '9':
          lex->flags |= LEXF_USE_LAST_CHAR;
          decimal = LexInt(lex, 10);
          lex->flags |= LEXF_USE_LAST_CHAR;
          break;
        default:;
        }
        if (lex->cur_char == 'e' || lex->cur_char == 'E') {
          lex->flags &= ~LEXF_USE_LAST_CHAR;
          goto exponet;
        }
        lex->flags |= LEXF_USE_LAST_CHAR;
        lex->integer = integer;
        goto fin_f64;
        break;
      default:
        lex->integer = integer;
        if (lex->cur_char == 'p' || lex->cur_char == 'P') {
          int64_t pch1 = LexAdvChr(lex), pch2 = LexAdvChr(lex);
          if (pch1 == '3' && pch2 == '2')
            lex->flags |= LEXF_POSIT32;
          else if (pch1 == '6' && pch2 == '4')
            lex->flags |= LEXF_POSIT64;
          else {
            LexErr(lex, "Invalid posit suffix.");
            return lex->cur_tok = ERR;
          }
          return lex->cur_tok = TK_I64;
        }
        lex->flags |= LEXF_USE_LAST_CHAR;
        return lex->cur_tok = TK_I64;
      }
    } else
      //
      // We checked the first digit and checked for 0.
      // Use it again in LexInt as we found no use for it here.
      //
      lex->flags |= LEXF_USE_LAST_CHAR;
    integer = LexInt(lex, base);
    lex->flags |= LEXF_USE_LAST_CHAR;
    if (integer == ERR && (lex->flags & LEXF_ERROR))
      return lex->cur_tok = ERR;
    lex->integer = integer;
    if (lex->cur_char == '.' && !LexEndsAtEllipsis(lex)) {
      lex->flags &= ~LEXF_USE_LAST_CHAR;
      goto decimal_chk;
    }
    if (lex->cur_char == 'e' || lex->cur_char == 'E') {
      lex->flags &= ~LEXF_USE_LAST_CHAR;
      goto exponet;
    }
    if (lex->cur_char == 'p' || lex->cur_char == 'P') {
      lex->flags &= ~LEXF_USE_LAST_CHAR;
      int64_t pch1 = LexAdvChr(lex), pch2 = LexAdvChr(lex);
      if (pch1 == '3' && pch2 == '2')
        lex->flags |= LEXF_POSIT32;
      else if (pch1 == '6' && pch2 == '4')
        lex->flags |= LEXF_POSIT64;
      else {
        LexErr(lex, "Invalid posit suffix.");
        return lex->cur_tok = ERR;
      }
    }
    return lex->cur_tok = TK_I64;
    break;
  case '(':
    return lex->cur_tok = '(';
    break;
  case ')':
    return lex->cur_tok = ')';
    break;
  case '{':
    return lex->cur_tok = '{';
    break;
  case '}':
    return lex->cur_tok = '}';
    break;
  case '[':
    return lex->cur_tok = '[';
    break;
  case ']':
    return lex->cur_tok = ']';
    break;
  case '.':
    switch (chr1 = LexAdvChr(lex)) {
    case '.':
      if ('.' != LexAdvChr(lex)) {
        LexErr(lex, "Expected 3 dots.");
        return ERR;
      }
      return lex->cur_tok = TK_DOT_DOT_DOT;
      break;
    default:
      lex->flags |= LEXF_USE_LAST_CHAR;
      return lex->cur_tok = '.';
    }
    break;

  case '~':
    return lex->cur_tok = '~';
  case '?':
    return lex->cur_tok = '?';
  case '+': case '-': case '=': case '!': case '*': case '/': case '%':
  case '<': case '>': case '&': case '|': case '^': {
    int first=chr1;
    unsigned kind=AiwnHolyCPair((unsigned)first,(unsigned)LexAdvChr(lex));
    if (kind==AIWN_PAIR_LINE_COMMENT) {
      LexSkipTillNewLine(lex);
      goto re_enter;
    }
    if (kind==AIWN_PAIR_BLOCK_COMMENT) {
      LexSkipMultlineComment(lex);
      goto re_enter;
    }
    if (kind==AIWN_PAIR_SHL || kind==AIWN_PAIR_SHR) {
      if (LexAdvChr(lex)=='=')
        return lex->cur_tok=kind==AIWN_PAIR_SHL ? TK_LSH_EQ : TK_RSH_EQ;
      lex->flags|=LEXF_USE_LAST_CHAR;
    }
    unsigned token=seed_pair_token[kind];
    if (token) return lex->cur_tok=token;
    lex->flags|=LEXF_USE_LAST_CHAR;
    return lex->cur_tok=first;
  }
  case '"':
    if (ERR == LexString(lex, '"'))
      return lex->cur_tok = ERR;
    return lex->cur_tok = TK_STR;
    break;
  case '\'':
    memset(lex->string, 0, 8);
    if (ERR == LexString(lex, '\''))
      return ERR;
    if (strlen(lex->string) > 8) {
      LexErr(lex, "String constant too long!");
      return ERR;
    }
    {
      uint64_t ch_val = 0;
      for (int i = 0; i < 8; i++)
        ch_val |= (uint64_t)(unsigned char)lex->string[i] << (i * 8);
      lex->integer = (int64_t)ch_val;
    }
    return lex->cur_tok = TK_CHR;
    break;
  case '_':
  case '@':
  case 'a' ... 'z':
  case 'A' ... 'Z':
  case 0x80 ... 0xff:
    lex->string[idx++] = (char)chr1;
    // Fast direct-buffer identifier scan when inside an active file buffer.
    if (__builtin_expect(!(lex->flags & LEXF_USE_LAST_CHAR) && lex->file, 1)) {
      CLexFile *fl = lex->file;
      const unsigned char *text = (const unsigned char *)fl->text;
      int64_t pos = fl->pos;
      int64_t start_pos = pos;
#if defined(AIR_EXPERIMENTAL_SHARED_LEX_SPAN) && AIR_EXPERIMENTAL_SHARED_LEX_SPAN
      size_t room = (size_t)(STR_LEN - idx - 1);
      const unsigned char *begin = text + pos;
      const unsigned char *end = air_lex_class_end(
          begin, room, air_lex_id_class(AIR_LEX_DIALECT_HOLYC),
          AIR_LEX_ID_CONT, (unsigned char *)lex->string + idx);
      int64_t span = end - begin;
      idx += span;
      pos += span;
      fl->col += pos - start_pos;
      fl->pos = pos;
      if (__builtin_expect((size_t)span == room &&
                             LexIdentCont(text[pos]), 0)) {
        LexErr(lex, "Name is too long.");
        return lex->cur_tok = ERR;
      }
      static _Thread_local int shared_span_seen;
      if (__builtin_expect(!shared_span_seen, 0) && span) {
        shared_span_seen = 1;
        if (getenv("AIWN_SHARED_LEX_TRACE"))
          fputs("shared-lex-span: HolyC C bootstrap identifier continuation\n", stderr);
      }
#else
      for (;;) {
        unsigned char c = text[pos];
        if (!LexIdentCont(c))
          break;
        if (__builtin_expect(idx + 1 >= STR_LEN, 0)) {
          fl->col += pos - start_pos;
          fl->pos = pos;
          LexErr(lex, "Name is too long.");
          return lex->cur_tok = ERR;
        }
        lex->string[idx++] = (char)c;
        pos++;
      }
      fl->col += pos - start_pos;
      fl->pos = pos;
#endif
      if (__builtin_expect(text[pos] != 0 && text[pos] != 5 && text[pos] != '\r', 1)) {
        lex->string[idx++] = 0;
        if (!(lex->flags & LEXF_NO_EXPAND)) {
          define = (CHashDefineStr *)HashFind(lex->string, Fs->hash_table,
                                              HTT_DEFINE_STR, 1);
          if (define) {
            new_file = A_MALLOC(sizeof(CLexFile), NULL);
            new_file->dir = NULL;
            new_file->last = lex->file;
            new_file->filename = A_STRDUP(define->base.str, NULL);
            new_file->pos = new_file->col = new_file->ln = 0;
            new_file->text = A_STRDUP(define->data, NULL);
            lex->file = new_file;
            goto re_enter;
          }
        }
        lex->str_len = idx;
        return lex->cur_tok = TK_NAME;
      }
    }
    for (;;) {
      chr1 = LexAdvChr(lex);
      if (LexIdentCont(chr1)) {
        if (idx + 1 >= STR_LEN) {
          LexErr(lex, "Name is too long.");
          return lex->cur_tok = ERR;
        }
        lex->string[idx++] = chr1;
      } else {
        lex->flags |= LEXF_USE_LAST_CHAR;
        lex->string[idx++] = 0;
        if (!(lex->flags & LEXF_NO_EXPAND)) {
          define = (CHashDefineStr *)HashFind(lex->string, Fs->hash_table,
                                              HTT_DEFINE_STR, 1);
          if (define) {
            if (lex->file && lex->file->pos > 0)
              lex->file->pos--;
            lex->flags &= ~LEXF_USE_LAST_CHAR;
            new_file = A_MALLOC(sizeof(CLexFile), NULL);
            new_file->dir = NULL;
            new_file->last = lex->file;
            new_file->filename = A_STRDUP(define->base.str, NULL);
            new_file->pos = new_file->col = new_file->ln = 0;
            new_file->text = A_STRDUP(define->data, NULL);
            lex->file = new_file;
            goto re_enter;
          }
        }
        lex->str_len = idx;
        return lex->cur_tok = TK_NAME;
      }
    }
    break;
  case '#':
    old_flags = lex->flags;
    if (TK_NAME == Lex(lex)) {
      if (!strcmp(lex->string, "help_file")) {
        Lex(lex); // Go past string
        LexWarn(lex, "AIWN ignore's #help_file's ignored by the C side");
        goto re_enter;
      } else if (!strcmp(lex->string, "help_index")) {
        Lex(lex); // Go past string
        LexWarn(lex, "AIWN ignore's #help_index's ignored by the C side");
        goto re_enter;
      } else if (!strcmp(lex->string, "assert")) {
        LexWarn(lex, "AIWN ignore's #assert's and other JIT shennangins");
        goto re_enter;
      } else if (!strcmp(lex->string, "if")) {
        lex->flags |= LEXF_UNTIL_NEWLINE;
        CCmpCtrl *cc = CmpCtrlNew(lex);
        char *code;
        int64_t ret = 0;
        CodeCtrlPush(cc);
        Lex(lex);
        if (ParseExpr(cc, 0)) {
          CIRNode *rtrn = CirNew(cc->code_ctrl);
          rtrn->op = IC_RET;
          CirInsTail(cc->code_ctrl, rtrn);
          if ((code = Compile(cc, NULL, NULL, NULL)) != NULL) {
            ret = FFI_CALL_TOS_0(code);
          }
          A_FREE(code);
        }
        CodeCtrlPop(cc);
        CmpCtrlDel(cc);
        if (ret)
          goto re_enter;
        goto if_fail;
      } else if (!strcmp(lex->string, "ifaot")) {
        // AIWN will only AOT compile for you,the JIT will be
        // handled by the newly compiled compiler
        goto re_enter;
      } else if (!strcmp(lex->string, "ifjit")) {
        // AIWN will only AOT compile for you,the JIT will be
        // handled by the newly compiled compiler
        goto if_fail;
      } else if (!strcmp(lex->string, "endif")) {
        goto re_enter;
      } else if (!strcmp(lex->string, "else")) {
        in_else = 1;
        // You are here are you passed the initial #if statement?
        // Otherwise you would be searching for an #else
        goto if_fail;
      } else if (!strcmp(lex->string, "ifndef")) {
        old_flags = lex->flags;
        lex->flags |= LEXF_NO_EXPAND;
        if (TK_NAME != Lex(lex)) {
          LexErr(lex, "Expected a name for #ifndef.");
          return lex->cur_tok = ERR;
        }
        lex->flags = old_flags;
        if (HashFind(lex->string, Fs->hash_table, HTT_DEFINE_STR, 1)) {
          in_else = 0;
          goto if_fail;
        } else
          in_else = 1;
        goto if_pass;
      }
      if (!strcmp(lex->string, "ifdef")) {
        old_flags = lex->flags;
        lex->flags |= LEXF_NO_EXPAND;
        if (TK_NAME != Lex(lex)) {
          LexErr(lex, "Expected a name for #ifdef.");
          return lex->cur_tok = ERR;
        }
        lex->flags = old_flags;
        if (!HashFind(lex->string, Fs->hash_table, HTT_DEFINE_STR, 1)) {
          in_else = 0;
        if_fail:
          //
          // idx is the current nesting level,it increases every time
          // we encounter a #ifdef(and it's freinds)
          //
          // #ifdef A // idx==1
          // #ifdef B // idx==2
          // #ifdef C // idx==2
          // #endif // idx==1
          // #endif // idx==0
          //
          idx = 1;
          // Skip the inactive text at line level: a directive is a '#'
          // that begins a line (after blanks).  Never tokenize the skipped
          // text, so a quote inside it (for example in '#ifdef'-ed code
          // containing '#' or an unterminated string) cannot open string
          // mode and swallow the following active source.
          //
          // idx is the current nesting level,it increases every time
          // we encounter a #ifdef(and it's freinds)
          //
          // #ifdef A // idx==1
          // #ifdef B // idx==2
          // #ifdef C // idx==2
          // #endif // idx==1
          // #endif // idx==0
          int at_line_start = 0;
          while (idx) {
            chr1 = LexAdvChr(lex);
            if (chr1 == 0)
              return lex->cur_tok = 0;
            if (chr1 == ERR)
              return lex->cur_tok = ERR;
            if (chr1 == '\n') {
              at_line_start = 1;
              continue;
            }
            if (at_line_start &&
                (chr1 == ' ' || chr1 == '\t' || chr1 == '\r'))
              continue;
            if (!at_line_start)
              continue; // rest of an ordinary or directive line
            if (chr1 != '#') {
              at_line_start = 0;
              continue;
            }
            at_line_start = 0;
            if (TK_NAME != Lex(lex)) {
              LexErr(lex, "Stray '#' in program.");
              return lex->cur_tok = ERR;
            }
            if (!in_else && !strcmp(lex->string, "else")) {
              if (!--idx)
                goto if_pass;
            } else if (!strcmp(lex->string, "endif")) {
              if (!--idx)
                goto re_enter;
            } else if (__IsCondDirective(lex->string)) {
              idx++;
            }
          }
        } else {
        if_pass:;
          in_else = 1;
        }
        lex->flags = old_flags;
        goto re_enter;
      }
      if (!strcmp(lex->string, "include")) {
        if (TK_STR != Lex(lex)) {
          LexErr(lex, "Expected a string for #include.");
          return lex->cur_tok = ERR;
        }
        actual_file = lex->file;
        while (actual_file) {
          if (actual_file->is_file)
            break;
          actual_file = actual_file->last;
        }
        if (actual_file) {
          if (actual_file->dir) {
            size_t dlen = strlen(actual_file->dir);
            size_t slen = strlen(lex->string);
            char *path = A_MALLOC(dlen + 1 + slen + 1, NULL);
            memcpy(path, actual_file->dir, dlen);
            path[dlen] = '/';
            memcpy(path + dlen + 1, lex->string, slen + 1);
            f = fopen(path, "rb");
            if (f) {
              char *slash = strrchr(path, '/');
              if (slash)
                *slash = 0;
              dir = path;
            } else {
              A_FREE(path);
              dir = NULL;
            }
          } else
            goto normal;
        } else {
        normal:
          f = fopen(lex->string, "rb");
          if (!strrchr(lex->string, '/')) {
            dir = __AIWNIOS_StrDup(".", NULL);
          } else {
            dir = __AIWNIOS_StrDup(lex->string, NULL);
            *strrchr(dir, '/') = 0;
          }
        }
        if (!f) {
          LexErr(lex, "I can't find file '%s'.", lex->string);
          return lex->cur_tok = ERR;
        }

        fseek(f, 0, SEEK_END);
        idx = ftell(f);
        fseek(f, 0, SEEK_SET);
        idx -= ftell(f);
        new_file = A_MALLOC(sizeof(CLexFile), NULL);
        new_file->text = A_CALLOC(idx + 1, NULL);
        new_file->dir = dir;
        if (idx > 0) {
          size_t got = fread(new_file->text, 1, (size_t)idx, f);
          (void)got;
        }
        fclose(f);
        new_file->is_file = 1;
        new_file->last = lex->file;
        new_file->filename = A_STRDUP(lex->string, NULL);
        new_file->pos = new_file->col = new_file->ln = 0;
        lex->file = new_file;
        goto re_enter;
      } else if (!strcmp(lex->string, "define")) {
        lex->flags |= LEXF_NO_EXPAND;
        if (TK_NAME != Lex(lex)) {
          LexErr(lex, "Expected a name for #define.");
          return lex->cur_tok = ERR;
        }
        lex->flags &= ~LEXF_NO_EXPAND;
        strcpy(macro_name, lex->string);
        strcpy(lex->string, "");
        define = A_CALLOC(sizeof(CHashDefineStr), NULL);
        define->base.str = A_STRDUP(macro_name, NULL);
        define->base.type = HTT_DEFINE_STR;
        define->src_link = LexSrcLink(lex, NULL);
        idx = 0;
        while ((chr1 = LexAdvChr(lex)) != 0) {
          switch (chr1) {
            break;
          //
          // When we get a '/',it could mean a '//',a '/*',or even just a slash
          // So check for all orf these conditions
          //
          case '/':
            if ('/' == (chr1 = LexAdvChr(lex))) {
              LexSkipTillNewLine(lex);
            add_macro:
              lex->string[idx++] = 0;
              define->data = A_STRDUP(lex->string, NULL);
              HashAdd(&define->base, Fs->hash_table);
              // Lex next item
              goto re_enter;
            } else if (chr1 == '*') {
              LexSkipMultlineComment(lex);
              goto add_macro;
            } else {
              // Is just a '/',but we didnt use the last character so re-use it
              lex->flags |= LEXF_USE_LAST_CHAR;
              if (idx + 1 >= (int64_t)sizeof(lex->string)) {
                LexErr(lex, "#define body exceeds buffer size.");
                return lex->cur_tok = ERR;
              }
              lex->string[idx++] = '/';
            }
            break;
          case '\\':
            LexSkipTillNewLine(lex);
            break;
          case '\n':
            if (idx + 1 >= (int64_t)sizeof(lex->string)) {
              LexErr(lex, "#define body exceeds buffer size.");
              return lex->cur_tok = ERR;
            }
            lex->string[idx++] = '\n';
            goto add_macro;
            break;
          default:
            if (idx + 1 >= (int64_t)sizeof(lex->string)) {
              LexErr(lex, "#define body exceeds buffer size.");
              return lex->cur_tok = ERR;
            }
            lex->string[idx++] = chr1;
          }
        }
        goto add_macro;
      }
    } else {
      LexErr(lex, "Stray '#' in program.");
      return lex->cur_tok = ERR;
    }
    break;
  case 0:
    return lex->cur_tok = 0;
  }
  LexErr(lex, "Unexpected charactor '%c'.", chr1);
  return lex->cur_tok = ERR;
}

/* ---- Shared token stream ------------------------------------------------
 * Lex() keeps the legacy CLexer fields authoritative. The wrapper projects
 * the returned token into the shared AirToken record and exposes a pull
 * stream over the lexer. The projection is a pure view: it never changes
 * cur_tok, string, integer, flt or the file stack. */

static const char *LexPunctText(int64_t tk) {
  switch (tk) {
  case TK_INC_INC: return "++";
  case TK_DEC_DEC: return "--";
  case TK_AND_AND: return "&&";
  case TK_XOR_XOR: return "^^";
  case TK_OR_OR: return "||";
  case TK_EQ_EQ: return "==";
  case TK_NE: return "!=";
  case TK_LE: return "<=";
  case TK_GE: return ">=";
  case TK_LSH: return "<<";
  case TK_RSH: return ">>";
  case TK_ADD_EQ: return "+=";
  case TK_SUB_EQ: return "-=";
  case TK_MUL_EQ: return "*=";
  case TK_DIV_EQ: return "/=";
  case TK_MOD_EQ: return "%=";
  case TK_LSH_EQ: return "<<=";
  case TK_RSH_EQ: return ">>=";
  case TK_AND_EQ: return "&=";
  case TK_OR_EQ: return "|=";
  case TK_XOR_EQ: return "^=";
  case TK_ARROW: return "->";
  case TK_DOT_DOT_DOT: return "...";
  default: return NULL;
  }
}

/* Optional differential dump of the shared projection. AIWN_LEX_STREAM_DUMP
 * names an append-only file; the checker compares the shared fields with the
 * legacy CLexer fields for every token. The dump never changes lexer state. */
static FILE *LexDumpFile(void) {
  static _Thread_local int state;
  static _Thread_local FILE *f;
  if (!state) {
    const char *p = getenv("AIWN_LEX_STREAM_DUMP");
    state = -1;
    if (p && *p && (f = fopen(p, "a")) != NULL) {
      setvbuf(f, NULL, _IOLBF, 0);
      state = 1;
    }
  }
  return state == 1 ? f : NULL;
}

static void LexDumpHex(FILE *f, const char *s) {
  if (!s) {
    fputc('-', f);
    return;
  }
  for (; *s; s++)
    fprintf(f, "%02x", (unsigned char)*s);
}

static void LexDumpShared(CLexer *lex, int64_t tk, char value_kind) {
  FILE *f = LexDumpFile();
  if (!f)
    return;
  AirToken *t = &lex->tok;
  fprintf(f, "%lld|%d|", (long long)tk, (int)t->kind);
  LexDumpHex(f, t->text);
  fputc('|', f);
  LexDumpHex(f, lex->string);
  fprintf(f, "|%lld|%lld|%a|%a|%c\n", (long long)t->value.i64,
          (long long)lex->integer, t->value.f64, lex->flt, value_kind);
}

static void LexSharedFill(CLexer *lex, int64_t tk) {
  AirToken *t = &lex->tok;
  char value_kind = '-';
  memset(t, 0, sizeof *t);
  t->code = (int32_t)tk;
  if (lex->file)
    t->loc = (AirSourceLoc){lex->file->filename, (unsigned)(lex->file->ln + 1),
                            (unsigned)(lex->file->col + 1)};
  switch (tk) {
  case 0:
    t->kind = AIR_TOKEN_EOF;
    t->text = "";
    break;
  case '\n':
    t->kind = AIR_TOKEN_NL;
    t->text = "\n";
    break;
  case TK_NAME:
    t->kind = AIR_TOKEN_IDENT;
    t->text = lex->string;
    break;
  case TK_STR:
    t->kind = AIR_TOKEN_STRING;
    t->text = lex->string;
    break;
  case TK_CHR:
    t->kind = AIR_TOKEN_CHARACTER;
    t->value.i64 = lex->integer;
    value_kind = 'i';
    break;
  case TK_I64:
    t->kind = AIR_TOKEN_NUMBER;
    t->value.i64 = lex->integer;
    value_kind = 'i';
    break;
  case TK_F64:
    t->kind = AIR_TOKEN_NUMBER;
    t->value.f64 = lex->flt;
    value_kind = 'f';
    break;
  case TK_ERR:
  case ERR:
    t->kind = AIR_TOKEN_ERR;
    t->text = "";
    break;
  default:
    if (tk > 0 && tk < 128) {
      lex->tok_text[0] = (char)tk;
      lex->tok_text[1] = 0;
      t->kind = AIR_TOKEN_PUNCT;
      t->text = lex->tok_text;
    } else if ((t->text = LexPunctText(tk)) != NULL) {
      t->kind = AIR_TOKEN_PUNCT;
    } else {
      t->kind = AIR_TOKEN_OTHER;
      t->text = "";
    }
    break;
  }
  lex->tok_valid = 1;
  LexDumpShared(lex, tk, value_kind);
}

int64_t Lex(CLexer *lex) {
  int64_t tk = LexRaw(lex);
  LexSharedFill(lex, tk);
  return tk;
}

static const AirToken *LexStreamPeek(AirTokenStream *s) {
  CLexer *lex = s->state;
  return lex->tok_valid ? &lex->tok : NULL;
}

static const AirToken *LexStreamNext(AirTokenStream *s) {
  CLexer *lex = s->state;
  Lex(lex);
  return &lex->tok;
}

static const AirTokenStreamOps lex_token_stream_ops = {
    LexStreamPeek, LexStreamNext, NULL};

AirTokenStream *LexTokenStream(CLexer *lex) { return &lex->tok_stream; }

CLexer *LexerNew(char *filename, char *text) {
  static int init;
  if (!init) {
    struct {
      char *name;
      int64_t tok;
    } kws[] = {
        //{"include",TK_KW_INCLUDE},
        //{"define",TK_KW_DEFINE},
        {"union", TK_KW_UNION},
        {"catch", TK_KW_CATCH},
        {"class", TK_KW_CLASS},
        {"try", TK_KW_TRY},
        {"if", TK_KW_IF},
        {"else", TK_KW_ELSE},
        {"for", TK_KW_FOR},
        {"while", TK_KW_WHILE},
        {"extern", TK_KW_EXTERN},
        {"_extern", TK_KW__EXTERN},
        {"return", TK_KW_RETURN},
        {"sizeof", TK_KW_SIZEOF},
        {"_intern", TK_KW__INTERN},
        {"do", TK_KW_DO},
        {"asm", TK_KW_ASM},
        {"goto", TK_KW_GOTO},
        //{"exe",TK_KW_EXE},
        {"break", TK_KW_BREAK},
        {"switch", TK_KW_SWITCH},
        {"start", TK_KW_START},
        {"end", TK_KW_END},
        {"case", TK_KW_CASE},
        {"default", TK_KW_DEFUALT},
        {"public", TK_KW_PUBLIC},
        {"offset", TK_KW_OFFSET},
        {"import", TK_KW_IMPORT},
        {"_import", TK_KW__IMPORT},
        //{"ifdef",TK_KW_IFDEF},
        //{"ifndef",TK_KW_IFNDEF},
        //{"ifaot",TK_KW_IFAOT},
        //{"ifjit",TK_KW_IFJIT},
        //{"endif",TK_KW_ENDIF},
        //{"assert",TK_KW_ASSERT},
        {"reg", TK_KW_REG},
        {"noreg", TK_KW_NOREG},
        {"lastclass", TK_KW_LASTCLASS},
        {"no_warn", TK_KW_NOWARN},
        //{"help_index",TK_KW_HELP_INDEX},
        //{"help_file",TK_KW_HELP_FILE},
        {"static", TK_KW_STATIC},
        {"lock", TK_KW_LOCK},
        {"defined", TK_KW_DEFINED},
        {"interrupt", TK_KW_INTERRUPT},
        {"haserrcode", TK_KW_HASERRCODE},
        {"argpop", TK_KW_ARGPOP},
        {"noargpop", TK_KW_NOARGPOP},
    };
    int64_t i;
    CHashKeyword *kw;
    for (i = 0; i != sizeof(kws) / sizeof(*kws); i++) {
      kw = A_CALLOC(sizeof *kw, NULL);
      kw->base.type = HTT_KEYWORD;
      kw->base.str = A_STRDUP(kws[i].name, NULL);
      kw->tk = kws[i].tok;
      HashAdd(&kw->base, Fs->hash_table);
    }
    init = 1;
  }
  CLexer *new = A_CALLOC(sizeof(CLexer), NULL);
  new->tok_stream = (AirTokenStream){&lex_token_stream_ops, new};
  new->hc = HeapCtrlInit(NULL, Fs, 0);
  CLexFile *file = new->file = A_CALLOC(sizeof(CLexFile), new->hc);
  file->filename = A_STRDUP(filename, new->hc);
  file->text = A_STRDUP(text, new->hc);
  return new;
}

void LexerDel(CLexer *lex) {
  HeapCtrlDel(lex->hc);
  A_FREE(lex);
}

void LexerDump(CLexer *lex) {
  int64_t tok;
  while ((tok = Lex(lex)) != 0) {
    printf("TOK:");
    switch (tok) {
    case ERR:
      printf("ERR");
      break;
    case TK_I64:
      printf("I64:%lld", (long long)lex->integer);
      break;
    case TK_F64:
      printf("F64:%lf", lex->flt);
      break;
    case TK_NAME:
      printf("NAME:%s", lex->string);
      break;
    case TK_STR:
      printf("STRING:%s", lex->string);
      break;
    case TK_CHR: {
      char chs[8];
      for (int i = 0; i < 8; i++)
        chs[i] = (char)(((uint64_t)lex->integer >> (i * 8)) & 0xffu);
      printf("CHR:%.8s", chs);
      break;
    }
    case TK_ERR:
      printf("ERR");
      return;
    case TK_INC_INC:
      printf("++");
      break;
    case TK_DEC_DEC:
      printf("--");
      break;
    case TK_AND_AND:
      printf("&&");
      break;
    case TK_XOR_XOR:
      printf("^^");
      break;
    case TK_OR_OR:
      printf("||");
      break;
    case TK_EQ_EQ:
      printf("==");
      break;
    case TK_NE:
      printf("!=");
      break;
    case TK_LE:
      printf("<=");
      break;
    case TK_GE:
      printf(">=");
      break;
    case TK_LSH:
      printf("<<");
      break;
    case TK_RSH:
      printf(">>");
      break;
    case TK_ADD_EQ:
      printf("+=");
      break;
    case TK_SUB_EQ:
      printf("-=");
      break;
    case TK_MUL_EQ:
      printf("*=");
      break;
    case TK_DIV_EQ:
      printf("/=");
      break;
    case TK_LSH_EQ:
      printf("<<=");
      break;
    case TK_RSH_EQ:
      printf(">>=");
      break;
    case TK_AND_EQ:
      printf("&=");
      break;
    case TK_OR_EQ:
      printf("|=");
      break;
    case TK_XOR_EQ:
      printf("^=");
      break;
    case TK_ARROW:
      printf("->");
      break;
    case TK_DOT_DOT_DOT:
      printf("...");
      break;
    case TK_MOD_EQ:
      printf("%%=");
      break;
    default:
      if (tok < 0x100)
        printf("%c", (int)tok);
    }
    printf("\n");
  }
}
