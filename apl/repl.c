/* Interactive UTF-8 terminal REPL for AIRPL.
 *
 * Features:
 *  - Live ASCII -> APL glyph conversion: exact keyword spellings (`iota`, `rho`,
 *    `grade`, `rank`, `tr`, `<-`, `<=`, ...) convert cleanly to UTF-8 APL glyphs
 *    as you type (on Space when autoconv is enabled, or on Tab at any time).
 *  - Live fuzzy + prefix symbol suggestion bar below the prompt as you type
 *    ASCII, ranked over a flat static catalog (exact > prefix > word > fuzzy).
 *  - Subtle right-aligned bottom status hint (`Ctrl+? help · Tab→glyph`) sized
 *    to the live terminal width via TIOCGWINSZ.
 *  - Boxed quick-reference card popup triggered by Ctrl+? (0x1F), Alt+?, F1,
 *    or `]help`, preserving the active input buffer on return.
 *  - UTF-8 codepoint-aware line editing and flat ring-buffer history (no linked
 *    lists), with automatic non-TTY fallback when stdin is redirected. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <io.h>
#  include <windows.h>
#  ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#    define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#  endif
#  ifndef ENABLE_VIRTUAL_TERMINAL_INPUT
#    define ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200
#  endif
#  ifndef ENABLE_EXTENDED_FLAGS
#    define ENABLE_EXTENDED_FLAGS 0x0080
#  endif
#  define repl_strncasecmp _strnicmp
#else
#  include <strings.h>
#  include <poll.h>
#  include <sys/ioctl.h>
#  include <termios.h>
#  include <unistd.h>
#  define repl_strncasecmp strncasecmp
#endif
#include "apl.h"
#include "air/cpu.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
/* Windows Console + PowerShell + CMD + MSYS2 TTY abstraction (modeled on
 * Aiwnios c/tui.c): enables UTF-8 codepages & VT100 output, reads Win32
 * KEY_EVENT_RECORDs via ReadConsoleInputW, and translates them into the exact
 * same UTF-8 / ANSI byte stream consumed by the portable REPL line editor. */
typedef struct {
  HANDLE h_in, h_out;
  DWORD old_in_mode, old_out_mode;
  UINT old_in_cp, old_out_cp;
  int is_console;
  int is_msys_pty;
  unsigned char q[64];
  size_t qhead, qtail;
  uint16_t high_surrogate;
} WinReplTerm;

static WinReplTerm g_wterm = {
  INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, 0, 0, 0, 0, 0, 0, {0}, 0, 0, 0
};

static void wterm_push(unsigned char c) {
  if (g_wterm.qtail < sizeof g_wterm.q) g_wterm.q[g_wterm.qtail++] = c;
}

static void wterm_push_str(const char *s) {
  while (*s) wterm_push((unsigned char)*s++);
}

static void wterm_push_cp(uint32_t cp) {
  if (cp < 0x80u) {
    wterm_push((unsigned char)cp);
  } else if (cp < 0x800u) {
    wterm_push((unsigned char)(0xC0u | (cp >> 6)));
    wterm_push((unsigned char)(0x80u | (cp & 0x3Fu)));
  } else if (cp < 0x10000u) {
    wterm_push((unsigned char)(0xE0u | (cp >> 12)));
    wterm_push((unsigned char)(0x80u | ((cp >> 6) & 0x3Fu)));
    wterm_push((unsigned char)(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    wterm_push((unsigned char)(0xF0u | (cp >> 18)));
    wterm_push((unsigned char)(0x80u | ((cp >> 12) & 0x3Fu)));
    wterm_push((unsigned char)(0x80u | ((cp >> 6) & 0x3Fu)));
    wterm_push((unsigned char)(0x80u | (cp & 0x3Fu)));
  }
}

static int wterm_detect_msys_pty(HANDLE h) {
  if (GetFileType(h) != FILE_TYPE_PIPE) return 0;
  /* Check MSYS2/Cygwin mintty pipe name (`\msys-...-pty` or `\cygwin-...-pty`). */
  struct { DWORD len; WCHAR name[256]; } info;
  if (!GetFileInformationByHandleEx(h, FileNameInfo, &info, sizeof info)) return 0;
  size_t n = info.len / sizeof(WCHAR);
  if (n >= 255) n = 255;
  info.name[n] = 0;
  if ((wcsstr(info.name, L"msys-") || wcsstr(info.name, L"cygwin-")) &&
      wcsstr(info.name, L"-pty"))
    return 1;
  return 0;
}

static int wterm_init(void) {
  g_wterm.h_in = GetStdHandle(STD_INPUT_HANDLE);
  g_wterm.h_out = GetStdHandle(STD_OUTPUT_HANDLE);
  g_wterm.old_in_cp = GetConsoleCP();
  g_wterm.old_out_cp = GetConsoleOutputCP();
  SetConsoleCP(CP_UTF8);
  SetConsoleOutputCP(CP_UTF8);
  g_wterm.is_console = (g_wterm.h_in != INVALID_HANDLE_VALUE && g_wterm.h_in != NULL &&
                        g_wterm.h_out != INVALID_HANDLE_VALUE && g_wterm.h_out != NULL &&
                        GetConsoleMode(g_wterm.h_in, &g_wterm.old_in_mode) &&
                        GetConsoleMode(g_wterm.h_out, &g_wterm.old_out_mode));
  if (g_wterm.is_console) {
    DWORD out_m = g_wterm.old_out_mode | ENABLE_PROCESSED_OUTPUT |
                  ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    SetConsoleMode(g_wterm.h_out, out_m);
    return 1;
  }
  g_wterm.is_msys_pty = wterm_detect_msys_pty(g_wterm.h_in);
  return 0;
}

static void wterm_set_raw(int raw) {
  if (!g_wterm.is_console) return;
  if (raw) {
    DWORD in_m = ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    SetConsoleMode(g_wterm.h_in, in_m);
  } else {
    SetConsoleMode(g_wterm.h_in, g_wterm.old_in_mode);
  }
}

static void wterm_restore_all(void) {
  if (g_wterm.is_console) {
    SetConsoleMode(g_wterm.h_out, g_wterm.old_out_mode);
    SetConsoleMode(g_wterm.h_in, g_wterm.old_in_mode);
  }
  if (g_wterm.old_out_cp) SetConsoleOutputCP(g_wterm.old_out_cp);
  if (g_wterm.old_in_cp) SetConsoleCP(g_wterm.old_in_cp);
}

static int repl_read_byte(unsigned char *out) {
  if (!g_wterm.is_console) {
    DWORD nr = 0;
    if (!ReadFile(g_wterm.h_in, out, 1, &nr, NULL) || nr == 0) return 0;
    return 1;
  }
  while (g_wterm.qhead == g_wterm.qtail) {
    g_wterm.qhead = g_wterm.qtail = 0;
    INPUT_RECORD rec;
    DWORD nr = 0;
    if (!ReadConsoleInputW(g_wterm.h_in, &rec, 1, &nr) || nr == 0) return 0;
    if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) continue;
    KEY_EVENT_RECORD *ke = &rec.Event.KeyEvent;
    WORD vk = ke->wVirtualKeyCode;
    WCHAR wc = ke->uChar.UnicodeChar;
    int ctrl = (ke->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    int alt  = (ke->dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
    if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
        vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL || vk == VK_SCROLL)
      continue;
    if (vk == VK_F1) { wterm_push_str("\x1bOP"); continue; }
    if (vk == VK_LEFT) { wterm_push_str(ctrl ? "\x1b[1;5D" : "\x1b[D"); continue; }
    if (vk == VK_RIGHT) { wterm_push_str(ctrl ? "\x1b[1;5C" : "\x1b[C"); continue; }
    if (vk == VK_UP) { wterm_push_str("\x1b[A"); continue; }
    if (vk == VK_DOWN) { wterm_push_str("\x1b[B"); continue; }
    if (vk == VK_HOME) { wterm_push_str("\x1b[H"); continue; }
    if (vk == VK_END) { wterm_push_str("\x1b[F"); continue; }
    if (vk == VK_DELETE) { wterm_push_str("\x1b[3~"); continue; }
    if (vk == VK_BACK) { wterm_push(127); continue; }
    if (vk == VK_TAB) { wterm_push(9); continue; }
    if (vk == VK_RETURN) { wterm_push(13); continue; }
    if (vk == VK_ESCAPE) { wterm_push(27); continue; }
    if (ctrl && (vk == VK_OEM_2 || wc == 31 || wc == '?')) { wterm_push(31); continue; }
    if (alt && (wc == '?' || vk == VK_OEM_2)) { wterm_push_str("\x1b?"); continue; }
    if (ctrl && vk >= 'A' && vk <= 'Z') { wterm_push((unsigned char)(vk - 'A' + 1)); continue; }
    if (wc >= 0xD800 && wc <= 0xDBFF) { g_wterm.high_surrogate = (uint16_t)wc; continue; }
    if (wc >= 0xDC00 && wc <= 0xDFFF && g_wterm.high_surrogate) {
      uint32_t cp = 0x10000u + (((uint32_t)g_wterm.high_surrogate - 0xD800u) << 10) +
                    ((uint32_t)wc - 0xDC00u);
      g_wterm.high_surrogate = 0;
      wterm_push_cp(cp);
      continue;
    }
    g_wterm.high_surrogate = 0;
    if (wc > 0) wterm_push_cp((uint32_t)wc);
  }
  *out = g_wterm.q[g_wterm.qhead++];
  return 1;
}
#else
static int repl_read_byte(unsigned char *out) {
  return read(STDIN_FILENO, out, 1) == 1 ? 1 : 0;
}
#endif

/* Interpret a whole CSI or SS3 key, including unknown parameter lists. A
 * suffix such as ";5D" must never end up in the APL expression. */
enum { RK_EOF = -1, RK_IGNORE = 256, RK_LEFT, RK_RIGHT, RK_UP, RK_DOWN,
       RK_HOME, RK_END, RK_DELETE, RK_WORD_LEFT, RK_WORD_RIGHT, RK_HELP,
       RK_PASTE, RK_END_PASTE, RK_ESCAPE };

/* An unaccompanied Escape cancels the palette. Outside it the historical
 * byte-stream decoder is unchanged. ReadConsole queues entire cursor keys. */
static bool repl_after_escape_ready(void) {
#ifdef _WIN32
  if (g_wterm.qhead < g_wterm.qtail) return true;
  if (g_wterm.is_console) return false;
  return WaitForSingleObject(g_wterm.h_in, 80) == WAIT_OBJECT_0;
#else
  struct pollfd pfd = {STDIN_FILENO, POLLIN, 0};
  return poll(&pfd, 1, 80) > 0;
#endif
}

static int repl_read_key_mode(int pending, int *after_escape) {
  unsigned char ch;
  if (pending >= 0) ch = (unsigned char)pending;
  else if (!repl_read_byte(&ch)) return RK_EOF;
  while (ch == 27) {
    if (after_escape && !repl_after_escape_ready()) return RK_ESCAPE;
    if (!repl_read_byte(&ch)) return RK_EOF;
    if (after_escape && ch != '[' && ch != 'O') {
      *after_escape = ch; return RK_ESCAPE; /* next byte belongs to the draft */
    }
    if (ch == '?') return RK_HELP;
    if (ch == 'b' || ch == 'f') return ch == 'b' ? RK_WORD_LEFT : RK_WORD_RIGHT;
    if (ch != '[' && ch != 'O') continue; /* standalone Escape, keep next key */
    char params[16];
    size_t n = 0;
    bool long_seq = false;
    while (repl_read_byte(&ch)) {
      if (ch < 32 || ch >= 127) break; /* a new control key or UTF-8 lead */
      if (ch < 0x40) {
        if (n + 1 < sizeof params) params[n++] = (char)ch;
        else long_seq = true;
        continue;
      }
      if (long_seq || ch > 0x7e) return RK_IGNORE;
      params[n] = 0;
      if (!strcmp(params, "1;5") && (ch == 'D' || ch == 'C'))
        return ch == 'D' ? RK_WORD_LEFT : RK_WORD_RIGHT;
      if (ch == '~') {
        if (!strcmp(params,"1") || !strcmp(params,"7")) return RK_HOME;
        if (!strcmp(params,"4") || !strcmp(params,"8")) return RK_END;
        if (!strcmp(params,"3")) return RK_DELETE;
        if (!strcmp(params,"11")) return RK_HELP;
        if (!strcmp(params,"200")) return RK_PASTE;
        if (!strcmp(params,"201")) return RK_END_PASTE;
      }
      if (n) return RK_IGNORE;
      switch (ch) {
      case 'A': return RK_UP; case 'B': return RK_DOWN;
      case 'C': return RK_RIGHT; case 'D': return RK_LEFT;
      case 'H': return RK_HOME; case 'F': return RK_END;
      case 'P': return RK_HELP; default: return RK_IGNORE;
      }
    }
    if (ch >= 32 && ch < 127) return RK_EOF; /* EOF in parameter list */
  }
  return ch;
}

static int repl_read_key(int pending) { return repl_read_key_mode(pending, NULL); }

/* Return a complete scalar's bytes, zero for invalid input, or -1 on EOF.
 * Preserve the first noncontinuation byte as the next input event. */
static int repl_utf8(unsigned char lead, unsigned char seq[4], int *pending) {
  if (lead < 0xc2 || lead > 0xf4) return 0;
  int n = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
  seq[0] = lead;
  for (int i = 1; i < n; ++i) {
    unsigned char c;
    if (!repl_read_byte(&c)) return -1;
    if ((c & 0xc0) != 0x80) { *pending = c; return 0; }
    seq[i] = c;
  }
  if ((lead == 0xe0 && seq[1] < 0xa0) || (lead == 0xed && seq[1] >= 0xa0) ||
      (lead == 0xf0 && seq[1] < 0x90) || (lead == 0xf4 && seq[1] >= 0x90)) return 0;
  return n;
}

typedef struct {
  const char *glyph;     /* UTF-8 APL glyph */
  const char *ascii;     /* canonical ASCII spelling */
  const char *keywords;  /* space-separated search terms */
  const char *brief;     /* short monadic / dyadic summary */
  uint8_t auto_space;    /* 1 = auto-convert exact ASCII word on Space */
} AplSymEntry;

static const AplSymEntry g_syms[] = {
  {"⍳", "iota",      "iota index range generator of find lookup", "index gen / index-of", 1},
  {"⍴", "rho",       "rho shape reshape dim size",                "shape / reshape",      1},
  {"⍉", "tr",        "tr transpose flip axes swap",               "transpose",            1},
  {"⌽", "rev",       "rev reverse rotate last axis",              "reverse / rotate",     1},
  {"⊖", "rev1",      "rev1 reverse rotate first axis",            "reverse1 / rotate1",   1},
  {"⍪", "table",     "table cat1 catenate first axis rows stack", "table / catenate1",    1},
  {"∊", "in",        "in member enlist flatten membership",       "enlist / member-of",   1},
  {"≢", "tally",     "tally count length rows leading",           "tally (leading dim)",  1},
  {"⍋", "grade",     "grade gradeup sort asc ascending order",    "grade up (sort asc)",  1},
  {"⍒", "gradedown", "gradedown sort desc descending order",      "grade down (sort)",    1},
  {"↑", "take",      "take head prefix first",                    "first / take",         1},
  {"↓", "drop",      "drop tail skip",                            "drop",                 1},
  {"⊃", "first",     "first head elem scalar disclose unbox",     "first / disclose",     1},
  {"⊂", "box",       "box enclose nest wrap",                     "enclose (box)",        1},
  {"≡", "match",     "match depth equal structural deep",         "depth / match",        1},
  {"⍬", "zilde",     "zilde empty numeric vector",                "empty numeric vector", 1},
  {"⊢", "right",     "right identity dex id",                     "same / right",         1},
  {"⊣", "left",      "left identity lev",                         "same / left",          1},
  {"×", "*",         "mul times multiply signum prod",            "signum / times",       0},
  {"÷", "%",         "div divide reciprocal quot",                "recip / divide",       0},
  {"⋆", "**",        "pow power exp exponent star",               "exp / power",          1},
  {"⍟", "ln",        "ln log logarithm base",                     "ln / log base",        1},
  {"⌊", "min",       "min floor lesser minimum",                  "floor / min",          1},
  {"⌈", "max",       "max ceil ceiling greater maximum",          "ceil / max",           1},
  {"|", "abs",       "abs mod residue modulo magnitude",          "abs / residue",        1},
  {"≤", "<=",        "le lte less equal",                         "less or equal",        1},
  {"≥", ">=",        "ge gte greater equal",                      "greater or equal",     1},
  {"≠", "!=",        "ne neq not equal diff",                     "not equal",            1},
  {"∧", "and",       "and logic bool",                            "logical and",          1},
  {"∨", "or",        "or logic bool",                             "logical or",           1},
  {"~", "not",       "not negate invert bool",                    "logical not",          1},
  {"←", "<-",        "assign bind set arrow",                     "assignment",           1},
  {"⋄", ";",         "diamond sep statement next",                "statement separator",  0},
  {"⍨", "self",      "self commute selfie swap dup",              "commute / selfie",     1},
  {"¨", "each",      "each map apply",                            "each",                 1},
  {"⍤", "rank",      "rank cell atop frame",                      "rank operator",        1},
  {"∘.", "o.",       "outer product cartesian table",             "outer product",        1},
  {"∘", "beside",    "beside compose curry bind jot",             "beside / bind",        1},
  {"⌿", "/1",        "reduce1 first axis compress1",              "reduce1 / compress1",  0},
  {"⍀", "\\1",       "scan1 first axis prefix",                   "scan1",                0},
  {"¯", "neg",       "high minus negative literal",               "negative literal",     0},
  {"⍵", "omega",     "omega right arg dfn w",                     "dfn right arg",        1},
  {"⍺", "alpha",     "alpha left arg dfn a",                      "dfn left arg",         1},
  {"∇", "rec",       "rec del self recurse dfn",                  "dfn self-recursion",   1},
  {"⎕", "quad",      "quad ct io system var tolerance origin",    "system var (⎕CT/⎕IO)", 1},
  {"⍝", "//",        "comment lamp note",                         "line comment",         0},
};
#define NUM_SYMS (sizeof(g_syms) / sizeof(g_syms[0]))

Z const char *repl_simd_tag(V) {
#if defined(__x86_64__) || defined(_M_X64)
  unsigned f = air_cpu_features();
  if (f & AIR_CPU_AVX512F) R "AVX-512F";
  if (f & AIR_CPU_AVX2)    R "AVX2";
  R "SSE2";
#elif defined(__aarch64__) || defined(_M_ARM64)
  R "NEON";
#elif defined(__riscv)
  R "RV64";
#else
  R "scalar";
#endif
}

Z V repl_show_refcard(V) {
  fputs("\r\n\x1b[2K", stdout);
  apl_print_refcard(stdout);
  fputs("\x1b[2mPress any key to return...\x1b[0m", stdout);
  fflush(stdout);
  unsigned char dummy = 0;
  (void)repl_read_byte(&dummy);
  fputs("\r\x1b[2K", stdout);
}

/* Fuzzy + prefix matcher: exact ASCII > ASCII prefix > keyword word prefix >
 * ordered subsequence match (prefers consecutive runs). Returns 0 on miss. */
static int score_sym(const AplSymEntry *e, const char *q, size_t qlen) {
  if (qlen == 0) return 0;
  size_t alen = strlen(e->ascii);
  if (alen == qlen && repl_strncasecmp(e->ascii, q, qlen) == 0)
    return 1000;
  if (alen > qlen && repl_strncasecmp(e->ascii, q, qlen) == 0)
    return 600 - (int)(alen - qlen) * 8;
  /* Word-start prefix in keywords */
  const char *p = e->keywords;
  while (*p) {
    while (*p == ' ') ++p;
    if (!*p) break;
    const char *w = p;
    while (*p && *p != ' ') ++p;
    size_t wlen = (size_t)(p - w);
    if (wlen >= qlen && repl_strncasecmp(w, q, qlen) == 0)
      return (wlen == qlen ? 500 : 380) - (int)(wlen - qlen) * 4;
  }
  /* Ordered subsequence fuzzy match over ascii + keywords */
  const char *hay = e->keywords;
  size_t qi = 0;
  int score = 120, streak = 0;
  for (const char *h = hay; *h && qi < qlen; ++h) {
    if (tolower((unsigned char)*h) == tolower((unsigned char)q[qi])) {
      qi++;
      streak++;
      score += streak * 10;
      if (h == hay || h[-1] == ' ') score += 20;
    } else {
      streak = 0;
    }
  }
  return (qi == qlen) ? score : 0;
}

typedef struct {
  int idx;
  int score;
} SymMatch;

static size_t find_sym_matches(const char *q, size_t qlen, SymMatch *out,
                               size_t max_out) {
  size_t n = 0;
  for (size_t i = 0; i < NUM_SYMS; ++i) {
    int sc = score_sym(&g_syms[i], q, qlen);
    if (sc <= 0) continue;
    /* Insert sorted descending into tiny flat top-K array (max_out <= 8). */
    size_t pos = n;
    while (pos > 0 && out[pos - 1].score < sc) {
      if (pos < max_out) out[pos] = out[pos - 1];
      pos--;
    }
    if (pos < max_out) {
      out[pos] = (SymMatch){(int)i, sc};
      if (n < max_out) n++;
    }
  }
  return n;
}

/* Compute UTF-8 visual display columns (all APL glyphs & ASCII are width 1). */
static size_t utf8_cols(const char *s, size_t bytes) {
  size_t cols = 0;
  for (size_t i = 0; i < bytes; ++i)
    if (((unsigned char)s[i] & 0xC0) != 0x80) cols++;
  return cols;
}

static size_t utf8_prev_char(const char *buf, size_t pos) {
  if (pos == 0) return 0;
  pos--;
  while (pos > 0 && (((unsigned char)buf[pos] & 0xC0) == 0x80)) pos--;
  return pos;
}

static size_t utf8_next_char(const char *buf, size_t len, size_t pos) {
  if (pos >= len) return len;
  pos++;
  while (pos < len && (((unsigned char)buf[pos] & 0xC0) == 0x80)) pos++;
  return pos;
}

/* Use whitespace-delimited words; never land inside a UTF-8 codepoint. */
static size_t repl_word_left(const char *buf, size_t cur) {
  while (cur && buf[cur-1] == ' ') --cur;
  while (cur && buf[cur-1] != ' ') cur = utf8_prev_char(buf, cur);
  return cur;
}
static size_t repl_word_right(const char *buf, size_t len, size_t cur) {
  while (cur < len && buf[cur] == ' ') ++cur;
  while (cur < len && buf[cur] != ' ') cur = utf8_next_char(buf, len, cur);
  return cur;
}

static int term_cols(void) {
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO scrn;
  if (g_wterm.h_out != INVALID_HANDLE_VALUE && g_wterm.h_out != NULL &&
      GetConsoleScreenBufferInfo(g_wterm.h_out, &scrn)) {
    /* Use visible viewport (srWindow), not scrollback width (dwSize.X). */
    int w = (int)(scrn.srWindow.Right - scrn.srWindow.Left + 1);
    if (w > 0) return w;
  }
  return 80;
#else
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
    return (int)ws.ws_col;
  return 80;
#endif
}

/* Allow completions only in code, not literal strings or comments. */
static bool repl_code_at_cursor(const char *buf, size_t cur) {
  /* Literal text and comment contents are never completion candidates. */
  bool quoted = false;
  for (size_t i = 0; i < cur; i++) {
    if (buf[i] == '\'') {
      if (quoted && i + 1 < cur && buf[i+1] == '\'') i++;
      else quoted = !quoted;
    } else if (!quoted && ((i + 1 < cur && buf[i] == '/' && buf[i+1] == '/') ||
                           (i + 3 <= cur && !memcmp(buf + i, "⍝", 3)))) {
      return false;
    }
  }
  return !quoted;
}

static size_t ascii_token_in_code(const char *buf, size_t cur, size_t *tok_start) {
  /* Check 2-char ASCII operator tokens (`<-`, `<=`, `>=`, `!=`, `**`, `o.`). */
  if (cur >= 2) {
    const char *p = buf + cur - 2;
    if ((p[0] == '<' && p[1] == '-') || (p[0] == '<' && p[1] == '=') ||
        (p[0] == '>' && p[1] == '=') || (p[0] == '!' && p[1] == '=') ||
        (p[0] == '*' && p[1] == '*') || (p[0] == 'o' && p[1] == '.')) {
      *tok_start = cur - 2;
      return 2;
    }
  }
  /* Otherwise scan backwards across ASCII letters/digits/underscore. */
  size_t s = cur;
  while (s > 0 && (isalnum((unsigned char)buf[s - 1]) || buf[s - 1] == '_')) s--;
  if (s < cur && isalpha((unsigned char)buf[s])) {
    *tok_start = s;
    return cur - s;
  }
  *tok_start = cur;
  return 0;
}

static size_t active_ascii_token(const char *buf, size_t cur, size_t *tok_start) {
  if (!repl_code_at_cursor(buf, cur)) { *tok_start = cur; return 0; }
  return ascii_token_in_code(buf, cur, tok_start);
}

/* Check whether `cur` is currently inside `{ ... }` (used for `a`/`w` Tab hints). */
static bool inside_braces(const char *buf, size_t cur) {
  int d = 0;
  for (size_t i = 0; i < cur; ++i) {
    if (buf[i] == '{') d++;
    else if (buf[i] == '}' && d > 0) d--;
  }
  return d > 0;
}

/* Compute visible terminal columns ignoring ANSI CSI SGR escapes (`\x1b[...m`). */
Z size_t utf8_vis_cols(const char *s) {
  size_t cols = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
    if (*p == 0x1b && p[1] == '[') {
      p += 2;
      while (*p && !((*p >= '@' && *p <= '~'))) ++p;
      if (!*p) break;
      continue;
    }
    if ((*p & 0xC0) != 0x80) cols++;
  }
  R cols;
}

void apl_print_refcard(FILE *out) {
  static const char *const rows[] = {
    " \x1b[1mScalar & Logic\x1b[0m    +  -  ×(*)  ÷(%)  ⋆(**)  ⍟(ln)  ⌊(min)  ⌈(max)  |(abs/mod)",
    "                   <  ≤(<=)  =  ≥(>=)  >  ≠(!=)  ∧(and)  ∨(or)  ~(not)  ¯(neg lit)",
    " \x1b[1mStructural\x1b[0m        ⍴(rho) shape/reshape  ⍳(iota) range/index-of  , cat  ⍪(table) cat1",
    "                   ⍉(tr)  ⌽(rev)  ⊖(rev1)  ≢(tally)  ↑(take)  ↓(drop)  ∊(in/enlist)",
    "                   ⊃(first/disclose)  ⊂(box)  ≡(match/depth)  ⍬(zilde)  ⍋/⍒ grade",
    " \x1b[1mTypes & SysVars\x1b[0m   BIT I8..I64 F64 C128(3J4) CHAR('s') BIG BIGF BOX  ⎕IO←1  ⎕CT←1e¯14",
    " \x1b[1mOperators\x1b[0m         f/ f⌿ reduce  f\\ f⍀ scan  M/Y compress  f⍨(self)  f¨(each)  f⍤r",
    "                   f.g inner (A +.× B)   ∘.g(o.g) outer   f∘g(beside)   ←(<-) assign",
    " \x1b[1mTrains & Dfns\x1b[0m     (f g) atop   (f g h) fork   (A g h) A-train   mean ← (+/ ÷ ≢)",
    "                   { ⍵(w)  ⍺(a)  ∇(rec)  cond : expr ⋄ ... }  fact ← {⍵≤1:1 ⋄ ⍵×∇⍵-1}",
    " \x1b[1mAPLcart\x1b[0m           Ctrl+G: examples, then Ctrl+R: full read-only reference",
    " \x1b[1mREPL & Bench\x1b[0m      \x1b[33mTab\x1b[0m ASCII→glyph  \x1b[33mSpace\x1b[0m auto-glyph (]autoconv)  \x1b[33m]bench\x1b[0m  \x1b[33m]type\x1b[0m",
    "                   \x1b[33mCtrl+?\x1b[0m/\x1b[33mF1\x1b[0m/\x1b[33m]help\x1b[0m  \x1b[33m]ct ]io ]bignum ]prec ]fast ]strict-fp ]idioms ]stats\x1b[0m",
  };
  const char *title = " AIRPL Quick Reference (Dyalog + ASCII) ";
  size_t inner = 86;
  DO(sizeof rows / sizeof rows[0], {
    size_t w = utf8_vis_cols(rows[i]) + 1;
    if (w > inner) inner = w;
  });
  size_t tw = utf8_vis_cols(title);
  size_t lbar = (inner > tw) ? (inner - tw) / 2 : 0;
  size_t rbar = (inner > tw + lbar) ? (inner - tw - lbar) : 0;

  fputs("\n\x1b[1;36m╭", out);
  DO(lbar, fputs("─", out));
  fputs(title, out);
  DO(rbar, fputs("─", out));
  fputs("╮\x1b[0m\n", out);
  DO(sizeof rows / sizeof rows[0], {
    size_t w = utf8_vis_cols(rows[i]);
    fputs("\x1b[1;36m│\x1b[0m", out);
    fputs(rows[i], out);
    DOK(p, inner - w, fputc(' ', out));
    fputs("\x1b[1;36m│\x1b[0m\n", out);
  });
  fputs("\x1b[1;36m╰", out);
  DO(inner, fputs("─", out));
  fputs("╯\x1b[0m\n", out);
  fflush(out);
}

static bool repl_replace_range(char *buf, size_t *len, size_t *cur, size_t cap,
                               size_t start, size_t end, const char *rep) {
  size_t rlen = strlen(rep);
  size_t old_len = end - start;
  if (*len - old_len + rlen >= cap) return false;
  memmove(buf + start + rlen, buf + end, *len - end + 1);
  memcpy(buf + start, rep, rlen);
  *len = *len - old_len + rlen;
  *cur = start + rlen;
  return true;
}

/* A tiny static, offline catalogue; only these tested examples can be inserted.
 * No table parsing, file access or query allocation on the input path. */
typedef struct { const char *pattern, *label, *tags, *example; } CartEntry;
static const CartEntry cart[] = {
#define APL_CART(line, pattern, label, tags, example, result) {pattern, label, tags, example},
#include "repl_aplcart.def"
#undef APL_CART
};
#define CART_COUNT (sizeof cart / sizeof cart[0])
#define CART_QUERY_CAP 96

/* ASCII-fold label and tag searches; the UTF-8 bytes of APL glyphs are
 * matched literally. Return a preference for a word start or field start. */
static int cart_part(const char *s, const char *q, size_t n) {
  size_t m = strlen(s);
  for (size_t i = 0; n <= m && i <= m - n; i++) {
    size_t j = 0;
    for (; j < n; j++) {
      unsigned char a = (unsigned char)s[i+j], b = (unsigned char)q[j];
      if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
      if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
      if (a != b) break;
    }
    if (j == n) return (i == 0 ? 8 : s[i-1] == ' ' ? 5 : 1)
                      + (i + n == m || s[i+n] == ' ' ? 2 : 0);
  }
  return 0;
}

static size_t cart_find(const char *q, size_t n, SymMatch *matches, size_t cap) {
  size_t count = 0;
  for (size_t i = 0; i < CART_COUNT; i++) {
    int score = 0;
    size_t k = 0;
    while (k < n) {
      while (k < n && q[k] == ' ') ++k;
      if (k == n) break;
      size_t start = k;
      while (k < n && q[k] != ' ') ++k;
      size_t len = k - start;
      int a = cart_part(cart[i].label, q + start, len);
      int b = cart_part(cart[i].tags, q + start, len);
      int c = cart_part(cart[i].pattern, q + start, len);
      if (!a && !b && !c) { score = -1; break; }
      score += a ? 12 + a : c ? 10 + c : b;
    }
    if (score < 0) continue;
    size_t pos = count;
    while (pos && matches[pos-1].score < score) {
      if (pos < cap) matches[pos] = matches[pos-1];
      --pos;
    }
    if (pos < cap) {
      matches[pos] = (SymMatch){(int)i, score};
      if (count < cap) ++count;
    }
  }
  return count;
}

/* Never treat a partial identifier, string, comment, or ]command as a guess.
 * A short word or an APL symbol/operator at the cursor can seed the palette. */
static size_t cart_seed(const char *buf, size_t len, size_t cur, size_t ts,
                        size_t tlen, size_t *start) {
  *start = cur;
  if (!cur || (tlen && (tlen < 2 || tlen > 32))) return 0;
  unsigned char last = (unsigned char)buf[cur-1];
  if (!tlen && last < 128 && !strchr("+-/.|\\~", last)) return 0;
  size_t first = 0;
  while (first < len && buf[first] == ' ') ++first;
  if (first < len && buf[first] == ']') return 0;
  if (cur < len && (isalnum((unsigned char)buf[cur]) || buf[cur] == '_')) return 0;
  if (tlen) {
    *start = ts; return tlen;
  }
  size_t p = cur;
  while (p && cur - p < 16) {
    size_t prev = utf8_prev_char(buf, p);
    unsigned char ch = (unsigned char)buf[prev];
    if (ch < 128 && !strchr("+-/.|\\~", ch)) break;
    p = prev;
  }
  if (cur - p < 2) return 0;
  *start = p; return cur - p;
}

/* Write at most 'cols' whole codepoints (same width convention as editor).
 * Only trusted catalogue strings or the validated single-line query get here. */
static size_t cart_clip(const char *s, int cols) {
  size_t len = strlen(s), bytes = 0, used = 0;
  while (bytes < len && (int)used < cols) {
    bytes = utf8_next_char(s, len, bytes); ++used;
  }
  fwrite(s, 1, bytes, stdout);
  return used;
}

static void render_prompt_and_bar(const AplCtx *ctx, const char *buf,
                                  size_t len, size_t cur, bool autoconv,
                                  int tab_idx) {
  int cols = term_cols();
  /* One visible row even for long input. APL glyphs occupy one column
   * under the editor's existing codepoint width convention. */
  int indent = cols >= 10 ? 6 : 0;
  int width = cols - indent - 1;
  if (width < 1) width = 1;
  size_t start = cur;
  for (int i = 0; i < width && start; ++i) start = utf8_prev_char(buf, start);
  size_t end = start;
  for (int i = 0; i < width && end < len; ++i) end = utf8_next_char(buf, len, end);
  fputs("\r\x1b[2K\x1b[36m", stdout);
  for (int i = 0; i < indent; ++i) putchar(' ');
  fputs("\x1b[0m", stdout);
  fwrite(buf + start, 1, end - start, stdout);

  /* 2. Status / live fuzzy suggestion bar on the line immediately below. */
  fputs("\r\n\x1b[2K", stdout);
  size_t ts = 0;
  bool in_code = repl_code_at_cursor(buf, cur);
  size_t tlen = in_code ? ascii_token_in_code(buf, cur, &ts) : 0;
  SymMatch matches[6];
  size_t nm = 0;
  if (tlen > 0) {
    /* Special-case single-letter `w`/`a` inside `{...}` as dfn arg hints. */
    if (tlen == 1 && inside_braces(buf, cur) &&
        (buf[ts] == 'w' || buf[ts] == 'a')) {
      const char *full = (buf[ts] == 'w') ? "omega" : "alpha";
      nm = find_sym_matches(full, strlen(full), matches, 6);
    } else {
      nm = find_sym_matches(buf + ts, tlen, matches, 6);
    }
  }

  size_t qs = 0, qlen = in_code ? cart_seed(buf, len, cur, ts, tlen, &qs) : 0;
  SymMatch idiom;
  bool cart_hit = qlen && cart_find(buf + qs, qlen, &idiom, 1);
  char cart_hint[128];
  const char *right_hint = "Ctrl+G idioms · Tab→glyph";
  if (cart_hit && nm) {
    snprintf(cart_hint, sizeof cart_hint, "APLcart: %s ^G", cart[idiom.idx].label);
    right_hint = cart_hint; /* preserve the symbol/Tab candidates at left */
  }
  size_t right_vis = utf8_cols(right_hint, strlen(right_hint));
  int budget = cols - (int)right_vis - 3;
  if (budget < 12) { right_hint = ""; right_vis = 0; budget = cols - 1; }

  char left_plain[512];
  size_t left_vis = 0;
  left_plain[0] = 0;
  if (cart_hit && !nm) {
    const CartEntry *e = &cart[idiom.idx];
    snprintf(left_plain, sizeof left_plain, "APLcart: %s  %s", e->label, e->pattern);
    left_vis = cart_clip(left_plain, budget);
  } else if (nm > 0) {
    int sel = (tab_idx >= 0 && (size_t)tab_idx < nm) ? tab_idx : 0;
    for (size_t i = 0; i < nm; ++i) {
      const AplSymEntry *e = &g_syms[matches[i].idx];
      char item[96];
      int n = snprintf(item, sizeof item, "%s%s %s (%s)",
                       i ? "  " : "", e->glyph, e->ascii, e->brief);
      if (n <= 0) break;
      size_t ivis = utf8_cols(item, (size_t)n);
      bool brief = (int)(left_vis + ivis) <= budget;
      if (!brief) {
        /* Try shorter `glyph ascii` form if full description won't fit. */
        n = snprintf(item, sizeof item, "%s%s %s", i ? "  " : "", e->glyph, e->ascii);
        ivis = utf8_cols(item, (size_t)n);
        if ((int)(left_vis + ivis) > budget) break;
      }
      if ((int)i == sel && brief) {
        fputs(i ? "  " : "", stdout);
        fprintf(stdout, "\x1b[1;36m%s\x1b[0m \x1b[33m%s\x1b[0m\x1b[2m(%s)\x1b[0m",
                e->glyph, e->ascii, e->brief);
        /* Approximate printed width accurately for right-alignment. */
        left_vis += (i ? 2 : 0) + utf8_cols(e->glyph, strlen(e->glyph)) + 1 +
                    strlen(e->ascii) + 2 + strlen(e->brief);
      } else {
        fputs(i ? "  " : "", stdout);
        fprintf(stdout, "\x1b[36m%s\x1b[0m \x1b[2m%s\x1b[0m", e->glyph, e->ascii);
        left_vis += (i ? 2 : 0) + utf8_cols(e->glyph, strlen(e->glyph)) + 1 +
                    strlen(e->ascii);
      }
    }
  } else {
    int n = snprintf(left_plain, sizeof left_plain,
                     "%s · ⎕IO←%d · ⎕CT←%.0e · %s(%s) · big:%s",
                     ctx->fast_math ? "fast" : (ctx->strict_fp_fold ? "strict-fp" : ctx->dyalog_vector_fold ? "default" : "unordered-fold"),
                     ctx->io,
                     ctx->ct,
                     ctx->use_jit ? "jit" : "ref",
                     repl_simd_tag(),
                     ctx->auto_bignum ? "on" : "off");
    (void)autoconv;
    if (n > 0) {
      left_vis = utf8_cols(left_plain, (size_t)n);
      if ((int)left_vis > budget) {
        /* Compact status bar for narrow terminals so fields never truncate mid-word. */
        n = snprintf(left_plain, sizeof left_plain,
                     "⎕IO←%d · ⎕CT←%.0e · %s · big:%s",
                     ctx->io, ctx->ct,
                     ctx->use_jit ? repl_simd_tag() : "ref",
                     ctx->auto_bignum ? "on" : "off");
        left_vis = (n > 0) ? utf8_cols(left_plain, (size_t)n) : 0;
      }
      if ((int)left_vis <= budget)
        fprintf(stdout, "\x1b[2m%s\x1b[0m", left_plain);
      else
        left_vis = 0;
    }
  }

  /* Pad cleanly so the help hint sits at the bottom-right corner. */
  int pad = cols - (int)left_vis - (int)right_vis - 1;
  if (pad > 0) {
    for (int k = 0; k < pad; ++k) fputc(' ', stdout);
    fprintf(stdout, "\x1b[2m%s\x1b[0m", right_hint);
  }

  /* Move cursor back up to the prompt line at exact visual column `6 + cur_cols`. */
  size_t ccol = (size_t)indent + utf8_cols(buf + start, cur - start);
  fputs("\x1b[1A\r", stdout);
  if (ccol) fprintf(stdout, "\x1b[%zuC", ccol);
  fflush(stdout);
}

#define REPL_HIST_MAX 128
#define REPL_LINE_CAP 4096

/* Bracketed paste inserts literal text, never submits a line or invokes a
 * shortcut. Keep it atomic: an oversized paste leaves the draft unchanged. */
static int repl_paste(char *buf, size_t *len, size_t *cur, size_t cap) {
  char paste[REPL_LINE_CAP];
  size_t n = 0, room = cap - 1 - *len;
  bool reject = false, cr = false;
  int pending = -1;
  for (;;) {
    int ch = repl_read_key(pending);
    pending = -1;
    if (ch == RK_EOF) return 0;
    if (ch == RK_END_PASTE) break;
    unsigned char seq[4];
    int k = 1;
    if (ch == '\n' && cr) { cr = false; continue; }
    cr = ch == '\r';
    if (ch == '\n' || ch == '\r' || ch == '\t') seq[0] = ' ';
    else if (ch >= 32 && ch < 127) seq[0] = (unsigned char)ch;
    else if (ch >= 0xc2 && ch <= 0xf4) {
      k = repl_utf8((unsigned char)ch, seq, &pending);
      if (k < 0) return 0;
    } else continue;
    if ((size_t)k > room - n) reject = true;
    if (!reject) { memcpy(paste + n, seq, (size_t)k); n += (size_t)k; }
  }
  if (reject) { putchar('\a'); return 1; }
  memmove(buf + *cur + n, buf + *cur, *len - *cur + 1);
  memcpy(buf + *cur, paste, n); *cur += n; *len += n;
  return 1;
}

static size_t cart_page_size(void) {
  int rows = 24;
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO info;
  if (GetConsoleScreenBufferInfo(g_wterm.h_out, &info))
    rows = (int)(info.srWindow.Bottom - info.srWindow.Top + 1);
#else
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row) rows = ws.ws_row;
#endif
  return rows <= 5 ? 1 : rows > 17 ? 12 : (size_t)rows - 5;
}

static void cart_row(const char *text, int width) {
  cart_clip(text, width);
  fputs("\r\n", stdout);
}

/* Reference-only data lives in read-only pages. Normal editing and the
 * runnable subset never walk these rows, and full records cannot be inserted. */
#include "repl_aplcart_reference.inc"
typedef struct { const char *syntax, *desc, *kind, *tags; } CartRef;
static CartRef cart_ref_row(unsigned i) {
  const char *p = (const char *)&cart_ref_storage + cart_ref_pages[i / CART_REF_PAGE_ROWS] + cart_ref_offsets[i];
  CartRef r;
  r.syntax = p; p += strlen(p) + 1;
  r.desc = p; p += strlen(p) + 1;
  r.kind = p; p += strlen(p) + 1;
  r.tags = p;
  return r;
}

static size_t cart_ref_filter(const char *q, size_t n, uint16_t *ids, size_t prev, bool narrow) {
  if (n && q[0] == '#') {
    unsigned id = 0;
    for (size_t j = 1; j < n; j++) {
      if (q[j] < '0' || q[j] > '9' || id > CART_REF_COUNT + 1) return 0;
      id = id * 10 + (unsigned)(q[j] - '0');
    }
    if (id < 2 || id > CART_REF_COUNT + 1) return 0;
    ids[0] = (uint16_t)(id - 2); return 1;
  }
  size_t count = 0, end = narrow ? prev : CART_REF_COUNT;
  for (size_t j = 0; j < end; j++) {
    unsigned i = narrow ? ids[j] : (unsigned)j;
    if (n) {
      CartRef r = cart_ref_row(i);
      bool match = true;
      for (size_t k = 0; k < n;) {
        while (k < n && q[k] == ' ') ++k;
        if (k == n) break;
        size_t first = k;
        while (k < n && q[k] != ' ') ++k;
        size_t len = k - first;
        if (!cart_part(r.desc, q+first, len) && !cart_part(r.syntax, q+first, len) &&
            !cart_part(r.kind, q+first, len) && !cart_part(r.tags, q+first, len)) {
          match = false; break;
        }
      }
      if (!match) continue;
    }
    ids[count++] = (uint16_t)i;
  }
  return count;
}

/* Source fields may be longer than a terminal row. Display them as data;
 * never pass them to printf as format strings or to the editor/evaluator. */
static void cart_detail_field(const char *label, const char *text, int width) {
  fputs("\x1b[36m", stdout); cart_row(label, width); fputs("\x1b[0m", stdout);
  size_t pos = 0, n = strlen(text);
  do {
    size_t end = pos;
    for (int c = 0; c < width && end < n; ++c) end = utf8_next_char(text, n, end);
    fwrite(text + pos, 1, end - pos, stdout); fputs("\r\n", stdout);
    if (end == pos) break;
    pos = end;
  } while (pos < n);
}

/* Search owns a separate query and a temporary screen. Only a successful
 * explicit acceptance can touch the user's draft, and it never submits. */
static int cart_palette(char *buf, size_t *len, size_t *cur, int *next_key) {
  char query[CART_QUERY_CAP] = {0};
  size_t ts = 0, cursor = *cur, start = cursor;
  bool in_code = repl_code_at_cursor(buf, cursor);
  size_t tlen = in_code ? ascii_token_in_code(buf, cursor, &ts) : 0;
  size_t qlen = in_code ? cart_seed(buf, *len, cursor, ts, tlen, &start) : 0;
  SymMatch matches[CART_COUNT];
  size_t nm = cart_find(buf + start, qlen, matches, CART_COUNT);
  if (!nm) { start = cursor; qlen = 0; nm = cart_find("", 0, matches, CART_COUNT); }
  memcpy(query, buf + start, qlen);
  size_t selected = 0;
  bool reference = false, details = false;
  uint16_t ref_ids[CART_REF_COUNT]; /* untouched until full catalogue selected */
  int ok = 1, pending = -1;
  fputs("\x1b[?1049h", stdout);
  for (;;) {
    int width = term_cols() - 1;
    size_t page = cart_page_size(), first = (selected / page) * page;
    char line[256];
    fputs("\x1b[H\x1b[J", stdout);
    if (reference) snprintf(line, sizeof line, "APLcart reference | %zu/%u matches (read-only)", nm, CART_REF_COUNT);
    else snprintf(line, sizeof line, "APLcart | %zu/%zu matches (offline)", nm, CART_COUNT);
    cart_row(line, width);
    snprintf(line, sizeof line, "Find: %s", query);
    cart_row(line, width);
    if (!nm) cart_row("No matches", width);
    if (reference && details && nm) {
      unsigned id = ref_ids[selected];
      CartRef r = cart_ref_row(id);
      snprintf(line, sizeof line, "Source row #%u (reference only)", id + 2);
      cart_row(line, width);
      cart_detail_field("Description", r.desc, width);
      cart_detail_field("Classification", r.kind, width);
      cart_detail_field("Source pattern", *r.syntax ? r.syntax : "[syntax not distributed]", width);
    } else {
      for (size_t j = first; j < nm && j - first < page; j++) {
        if (reference) {
          unsigned id = ref_ids[j];
          snprintf(line, sizeof line, "%c #%u %s", j == selected ? '>' : ' ', id+2, cart_ref_row(id).desc);
        } else {
          const CartEntry *e = &cart[matches[j].idx];
          snprintf(line, sizeof line, "%c %s  %s", j == selected ? '>' : ' ', e->label, e->pattern);
        }
        cart_row(line, width);
      }
      if (nm && !reference) {
        snprintf(line, sizeof line, "Insert: (%s)", cart[matches[selected].idx].example);
        cart_row(line, width);
      }
    }
    if (reference)
      cart_clip("Read only | Enter details/list | ^R examples | ^U clear | Esc close", width);
    else
      cart_clip("^R all references | Enter example | Tab template | ^U clear | Esc close", width);
    fflush(stdout);
    int ch = repl_read_key_mode(pending, next_key); pending = -1;
    if (ch == RK_EOF) { ok = 0; break; }
    if (ch == RK_ESCAPE || ch == 3 || ch == 7 || ch == 4) break;
    if (ch == 18) { /* Ctrl+R toggles vetted examples / full read-only reference. */
      reference = !reference; selected = 0; details = false;
      nm = reference ? cart_ref_filter(query, qlen, ref_ids, 0, false)
                     : cart_find(query, qlen, matches, CART_COUNT);
      continue;
    }
    if (ch == RK_UP || ch == 16) { if (selected) selected--; continue; }
    if (ch == RK_DOWN || ch == 14) { if (selected+1 < nm) selected++; continue; }
    if (ch == RK_HOME) { selected = 0; continue; }
    if (ch == RK_END) { selected = nm ? nm - 1 : 0; continue; }
    if (ch == 13 || ch == 10 || ch == 9) {
      if (!nm) continue;
      if (reference) { if (ch != 9) details = !details; continue; }
      const CartEntry *e = &cart[matches[selected].idx];
      snprintf(line, sizeof line, "(%s)", ch == 9 ? e->pattern : e->example);
      if (!repl_replace_range(buf, len, cur, REPL_LINE_CAP, start, cursor, line)) putchar('\a');
      break;
    }
    size_t old_len = qlen;
    if (ch == 21) { qlen = 0; }
    else if (ch == 127 || ch == 8) { qlen = utf8_prev_char(query, qlen); }
    else if (ch == RK_PASTE) {
      size_t end = qlen;
      if (!repl_paste(query, &qlen, &end, sizeof query)) { ok = 0; break; }
    } else if (ch >= 32 && ch < 127) {
      if (qlen + 1 < sizeof query) query[qlen++] = (char)ch;
    } else if (ch >= 0xc2 && ch <= 0xf4) {
      unsigned char seq[4];
      int n = repl_utf8((unsigned char)ch, seq, &pending);
      if (n < 0) { ok = 0; break; }
      if (qlen + (size_t)n < sizeof query) { memcpy(query + qlen, seq, (size_t)n); qlen += (size_t)n; }
    } else continue;
    query[qlen] = 0; selected = 0; details = false;
    nm = reference ? cart_ref_filter(query, qlen, ref_ids, nm, qlen > old_len)
                   : cart_find(query, qlen, matches, CART_COUNT);
  }
  fputs("\x1b[?1049l", stdout); fflush(stdout);
  return ok;
}

int apl_repl_run(AplCtx *ctx, int (*exec_line)(AplCtx *, const char *, bool)) {
#ifdef _WIN32
  if (!wterm_init()) {
    char buf[REPL_LINE_CAP];
    if (g_wterm.is_msys_pty) {
      fprintf(stdout, "AIRPL (Dyalog-referenced APL + %s AIR_SVEC JIT + 46 idioms · ]help)\n",
              repl_simd_tag());
      fflush(stdout);
    }
    for (;;) {
      if (g_wterm.is_msys_pty) { fputs("      ", stdout); fflush(stdout); }
      if (!fgets(buf, sizeof buf, stdin)) break;
      (void)exec_line(ctx, buf, true);
    }
    wterm_restore_all();
    return 0;
  }
#else
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    char buf[REPL_LINE_CAP];
    while (fgets(buf, sizeof buf, stdin)) {
      (void)exec_line(ctx, buf, true);
    }
    return 0;
  }

  struct termios orig_tio, raw_tio;
  if (tcgetattr(STDIN_FILENO, &orig_tio) != 0) {
    char buf[REPL_LINE_CAP];
    while (fgets(buf, sizeof buf, stdin))
      (void)exec_line(ctx, buf, true);
    return 0;
  }
  raw_tio = orig_tio;
  raw_tio.c_iflag &= ~(unsigned)(ICRNL | IXON);
  /* Disable ISIG so Ctrl+C arrives as 0x03 for line-cancel instead of
   * terminating the process while the terminal is still in raw mode. */
  raw_tio.c_lflag &= ~(unsigned)(ECHO | ICANON | IEXTEN | ISIG);
  raw_tio.c_cc[VMIN] = 1;
  raw_tio.c_cc[VTIME] = 0;
#endif

  char *hist[REPL_HIST_MAX];
  memset(hist, 0, sizeof hist);
  size_t hist_len = 0;
  bool autoconv = true;

  fprintf(stdout,
          "\x1b[1;36mAIRPL\x1b[0m \x1b[2m(Dyalog-referenced APL + trains + %s AIR_SVEC JIT + 46 idioms · Ctrl+? help)\x1b[0m\n",
          repl_simd_tag());
  fflush(stdout);

  char buf[REPL_LINE_CAP];
  for (;;) {
    size_t len = 0, cur = 0;
    buf[0] = 0;
    int hist_pos = (int)hist_len;
    char draft[REPL_LINE_CAP];
    size_t draft_len = 0, draft_cur = 0;
    int tab_idx = -1;

#ifdef _WIN32
    wterm_set_raw(1);
#else
    tcsetattr(STDIN_FILENO, TCSANOW, &raw_tio);
#endif
    fputs("\x1b[?2004h", stdout);
    render_prompt_and_bar(ctx, buf, len, cur, autoconv, tab_idx);

    bool eof = false;
    bool submit = false;
    int pending_ch = -1;
    while (!eof && !submit) {
      int ch = repl_read_key(pending_ch);
      pending_ch = -1;
      if (ch == RK_EOF) { eof = true; break; }

      if (ch == 4 || ch == RK_DELETE) { /* Ctrl+D or Delete */
        if (ch == 4 && len == 0) { eof = true; break; }
        if (cur < len) {
          size_t nxt = utf8_next_char(buf, len, cur);
          memmove(buf + cur, buf + nxt, len - nxt + 1);
          len -= (nxt - cur);
        }
        tab_idx = -1;
      } else if (ch == 3) { /* Ctrl+C: clear current line */
        len = 0; cur = 0; buf[0] = 0; tab_idx = -1; hist_pos = (int)hist_len;
      } else if (ch == 13 || ch == 10) { /* Enter */
        submit = true;
        break;
      } else if (ch == 7) { /* Ctrl+G: browse the offline APLcart subset */
        if (!cart_palette(buf, &len, &cur, &pending_ch)) { eof = true; break; }
        tab_idx = -1;
      } else if (ch == 31 || ch == RK_HELP) { /* Ctrl+? (POSIX Ctrl+_/Ctrl+? = 0x1F) */
        repl_show_refcard();
      } else if (ch == 9) { /* Tab: convert ASCII token to top fuzzy/prefix APL glyph */
        size_t ts = 0;
        size_t tlen = active_ascii_token(buf, cur, &ts);
        if (tlen > 0) {
          SymMatch matches[6];
          size_t nm = 0;
          if (tlen == 1 && inside_braces(buf, cur) &&
              (buf[ts] == 'w' || buf[ts] == 'a')) {
            const char *full = (buf[ts] == 'w') ? "omega" : "alpha";
            nm = find_sym_matches(full, strlen(full), matches, 6);
          } else {
            nm = find_sym_matches(buf + ts, tlen, matches, 6);
          }
          if (nm > 0) {
            const AplSymEntry *e = &g_syms[matches[0].idx];
            (void)repl_replace_range(buf, &len, &cur, sizeof buf, ts, cur, e->glyph);
          }
        }
        tab_idx = -1;
      } else if (ch == ' ') {
        if (autoconv) {
          size_t ts = 0;
          size_t tlen = active_ascii_token(buf, cur, &ts);
          if (tlen > 0) {
            for (size_t i = 0; i < NUM_SYMS; ++i) {
              if (g_syms[i].auto_space && strlen(g_syms[i].ascii) == tlen &&
                  memcmp(g_syms[i].ascii, buf + ts, tlen) == 0) {
                (void)repl_replace_range(buf, &len, &cur, sizeof buf, ts, cur,
                                         g_syms[i].glyph);
                break;
              }
            }
          }
        }
        if (len + 2 < sizeof buf) {
          memmove(buf + cur + 1, buf + cur, len - cur + 1);
          buf[cur++] = ' ';
          len++;
        }
        tab_idx = -1;
      } else if (ch == 127 || ch == 8) { /* Backspace */
        if (cur > 0) {
          size_t prev = utf8_prev_char(buf, cur);
          memmove(buf + prev, buf + cur, len - cur + 1);
          len -= (cur - prev);
          cur = prev;
        }
        tab_idx = -1;
      } else if (ch == 1 || ch == RK_HOME) { /* Ctrl+A Home */
        cur = 0;
      } else if (ch == 5 || ch == RK_END) { /* Ctrl+E End */
        cur = len;
      } else if (ch == 11) { /* Ctrl+K kill to end */
        buf[cur] = 0; len = cur;
      } else if (ch == 21) { /* Ctrl+U kill to start */
        memmove(buf, buf + cur, len - cur + 1);
        len -= cur; cur = 0;
      } else if (ch == 12) { /* Ctrl+L clear screen */
        fputs("\x1b[2J\x1b[H", stdout);
      } else if (ch == RK_LEFT || ch == 2) {
        cur = utf8_prev_char(buf, cur);
      } else if (ch == RK_RIGHT || ch == 6) {
        cur = utf8_next_char(buf, len, cur);
      } else if (ch == RK_WORD_LEFT || ch == RK_WORD_RIGHT || ch == 23) {
        size_t next = ch == RK_WORD_RIGHT ? repl_word_right(buf, len, cur) : repl_word_left(buf, cur);
        if (ch == 23) { memmove(buf + next, buf + cur, len - cur + 1); len -= cur - next; }
        cur = next;
      } else if (ch == RK_UP || ch == 16) {
        if (hist_pos > 0) {
          if (hist_pos == (int)hist_len) {
            memcpy(draft, buf, len + 1); draft_len = len; draft_cur = cur;
          }
          --hist_pos;
          len = strlen(hist[hist_pos]); memcpy(buf, hist[hist_pos], len + 1); cur = len;
        }
      } else if (ch == RK_DOWN || ch == 14) {
        if (hist_pos < (int)hist_len) {
          if (++hist_pos == (int)hist_len) {
            memcpy(buf, draft, draft_len + 1); len = draft_len; cur = draft_cur;
          } else {
            len = strlen(hist[hist_pos]); memcpy(buf, hist[hist_pos], len + 1); cur = len;
          }
        }
      } else if (ch == RK_PASTE) {
        if (!repl_paste(buf, &len, &cur, sizeof buf)) { eof = true; break; }
      } else if (ch >= 32 && ch < 127) {
        if (len + 2 < sizeof buf) {
          memmove(buf + cur + 1, buf + cur, len - cur + 1);
          buf[cur] = (char)ch;
          len++;
          cur++;
        }
        tab_idx = -1;
      } else if (ch >= 0xC2 && ch <= 0xF4) {
        unsigned char seq[4];
        int n = repl_utf8((unsigned char)ch, seq, &pending_ch);
        if (n < 0) { eof = true; break; }
        size_t slen = (size_t)n;
        if (slen && len + slen < sizeof buf) {
          memmove(buf + cur + slen, buf + cur, len - cur + 1);
          memcpy(buf + cur, seq, slen);
          len += slen; cur += slen;
        }
        tab_idx = -1;
      }

      render_prompt_and_bar(ctx, buf, len, cur, autoconv, tab_idx);
    }

    fputs("\x1b[?2004l", stdout);
    /* Clear the suggestion bar below the prompt and restore cooked TTY mode. */
    fputs("\r\n\x1b[2K\x1b[1A\r\x1b[2K", stdout);
    if (!eof) {
      fputs("\x1b[36m      \x1b[0m", stdout);
      fwrite(buf, 1, len, stdout);
      fputc('\n', stdout);
    }
    fflush(stdout);
#ifdef _WIN32
    wterm_set_raw(0);
#else
    tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
#endif

    if (eof) { fputc('\n', stdout); break; }
    if (len == 0) continue;

    /* Handle REPL-only `]autoconv` toggle inline before forwarding to exec_line. */
    const char *p = buf;
    while (*p == ' ' || *p == '\t') ++p;
    if (!strncmp(p, "]autoconv", 9)) {
      autoconv = !autoconv;
      printf("autoconv: %s\n", autoconv ? "on (Space converts ASCII keywords to APL glyphs)"
                                        : "off (use Tab to convert)");
      continue;
    }

    /* Push to flat history ring buffer. */
    if (hist_len == 0 || strcmp(hist[hist_len - 1], buf) != 0) {
      char *saved = strdup(buf);
      if (saved && hist_len == REPL_HIST_MAX) {
        free(hist[0]);
        memmove(&hist[0], &hist[1], (REPL_HIST_MAX - 1) * sizeof(char *));
        hist_len--;
      }
      if (saved) hist[hist_len++] = saved;
    }

    (void)exec_line(ctx, buf, true);
  }

  for (size_t i = 0; i < hist_len; ++i) free(hist[i]);
  return 0;
}
