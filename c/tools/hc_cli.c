/* human_calc.py's command line in C, on the public API :
 *
 *   hc                interactive: one line in, "= result" lines out; an empty line, "exit",
 *                     "quit" or end of input stops
 *   hc run <x>        runs x (several inputs separated by ";")
 *   hc debug <x>      the same with debug output
 *   hc -h             usage
 *
 * Special inputs: .help, .debug (toggles debug mode) and "#" (a comment). This is the
 * "combined" human_calc.py, without its test helpers: the C test runner is hc_test
 * (tests/test_runner.c), and test_special / test_encode are not ported.
 *
 * The environment works as for Python's Calc(): HC_DATE ("YYYY-MM-DD HH:MM:SS", a fixed local
 * clock), HC_ZONE_OFFSET (hours UTC is ahead of local time, used with HC_DATE) and HC_OVERRIDE
 * (a rates file in the format of test_currency.json, read when a conversion first needs
 * rates, and again after a failed read). Unlike Python, without HC_OVERRIDE there are no rates:
 * the C side makes no network calls, so conversions between currencies fail ("ERROR: In
 * 'in'") while same-currency math works. HC_CACHE does not apply.
 *
 * On Windows the console is read and written through the wide console API (UTF-16), and the
 * arguments come from GetCommandLineW, so non-ASCII text survives; redirected input and
 * output are UTF-8 bytes.
 */
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#if defined(_MSC_VER)
#pragma comment(lib, "shell32.lib")
#endif
#endif

#include "human_calc.h"
#include "rt/rt.h"
#include "rt/rt_arena.h"
#include "rt/py_str.h"
#include "rt/py_unicode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct cli {
    hc_engine *engine;
    rt_arena arena;              /* reset after every input line */
    const char *override_path;   /* HC_OVERRIDE */
} cli;

/* ---- console I/O ------------------------------------------------------------------------ */

#if defined(_WIN32)
static HANDLE g_console_out;
static HANDLE g_console_in;

static HANDLE cli_console(DWORD which)
{
    HANDLE h = GetStdHandle(which);
    DWORD mode;
    if (h == NULL || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) {
        return NULL;
    }
    return h;
}
#endif

static void cli_io_init(void)
{
#if defined(_WIN32)
    g_console_out = cli_console(STD_OUTPUT_HANDLE);
    g_console_in = cli_console(STD_INPUT_HANDLE);
    if (g_console_in == NULL) {
        (void)_setmode(_fileno(stdin), _O_BINARY);
    }
#endif
}

static void cli_write(const char *s, size_t n)
{
    if (n == 0) {
        return;
    }
#if defined(_WIN32)
    if (g_console_out != NULL && n < 0x10000000u) {
        int wn = MultiByteToWideChar(CP_UTF8, 0, s, (int)n, NULL, 0);
        wchar_t *w = wn > 0 ? (wchar_t *)malloc((size_t)wn * sizeof(wchar_t)) : NULL;
        if (w != NULL && MultiByteToWideChar(CP_UTF8, 0, s, (int)n, w, wn) == wn) {
            DWORD written = 0;
            fflush(stdout);
            WriteConsoleW(g_console_out, w, (DWORD)wn, &written, NULL);
            free(w);
            return;
        }
        free(w);
    }
#endif
    fwrite(s, 1, n, stdout);
}

static void cli_print(const char *s)
{
    cli_write(s, strlen(s));
}

/* input(): one line without its "\n". False at the end of input with nothing read (Python's
 * EOFError). The line is in the arena. */
static bool cli_input(rt_arena *arena, const char **line, size_t *len)
{
    rt_bb bb;
    bool any = false;
    fflush(stdout);
    rt_bb_init(&bb, arena);
#if defined(_WIN32)
    if (g_console_in != NULL) {
        wchar_t w[512];
        DWORD got = 0;
        for (;;) {
            char u[512 * 3];
            int un;
            if (!ReadConsoleW(g_console_in, w, (DWORD)RT_COUNTOF(w), &got, NULL) || got == 0) {
                break;
            }
            if (!any && w[0] == 0x1A) {
                return false;
            }
            any = true;
            un = WideCharToMultiByte(CP_UTF8, 0, w, (int)got, u, (int)sizeof(u), NULL, NULL);
            if (un > 0) {
                rt_bb_add(&bb, u, (size_t)un);
            }
            if (w[got - 1] == L'\n') {
                break;
            }
        }
        if (!any) {
            return false;
        }
        if (rt_bb_finish(&bb, line, len) != PYX_OK) {
            return false;
        }
        if (*len > 0 && (*line)[*len - 1] == '\n') {
            (*len)--;
        }
        if (*len > 0 && (*line)[*len - 1] == '\r') {
            (*len)--;
        }
        return true;
    }
#endif
    for (;;) {
        int c = getchar();
        char ch;
        if (c == EOF) {
            break;
        }
        any = true;
        if (c == '\n') {
            break;
        }
        ch = (char)c;
        rt_bb_add(&bb, &ch, 1);
    }
    if (!any) {
        return false;
    }
    if (rt_bb_finish(&bb, line, len) != PYX_OK) {
        return false;
    }
#if defined(_WIN32)
    if (*len > 0 && (*line)[*len - 1] == '\r') {
        (*len)--;
    }
#endif
    return true;
}

static void HC_CALL cli_debug_line(void *ctx, const char *line, size_t len)
{
    RT_UNUSED(ctx);
    cli_write(line, len);
    cli_write("\n", 1);
}

/* ---- the engine and its environment ----------------------------------------------------- */

static void cli_fatal(const char *what, const char *detail)
{
    fflush(stdout);
    fprintf(stderr, "hc: %s%s%s\n", what, detail != NULL ? ": " : "", detail != NULL ? detail : "");
    exit(1);
}

/* The value of a decimal digit (unicodedata.decimal: any Nd code point), or -1. Each run of
 * Nd code points is made of whole 0..9 sets (checked over Unicode 15.0 by gen_tables'
 * reference Python: no run has a different layout), so the value is the distance from the
 * start of its run, modulo 10. */
static int cli_decimal(uint32_t c)
{
    uint32_t start = c;
    if (c < 0x80u) {
        return c >= '0' && c <= '9' ? (int)(c - '0') : -1;
    }
    if (!py_uni_isdecimal(c)) {
        return -1;
    }
    while (start > 0 && py_uni_isdecimal(start - 1)) {
        start--;
    }
    return (int)((c - start) % 10u);
}

/* Whitespace for int(): CPython turns non-ASCII str.isspace() characters into spaces, then
 * skips only ASCII " \t\n\v\f\r" (U+001C..U+001F are refused). */
static bool cli_int_space(uint32_t c)
{
    if (c < 0x80u) {
        return c == ' ' || (c >= 0x09u && c <= 0x0Du);
    }
    return py_uni_isspace(c);
}

/* int(s) (base 10): surrounding whitespace, a sign, then decimal digits of any script with
 * single underscores between them, at most 4,300 digits (Python 3.12's int_max_str_digits).
 * The value saturates at +-CLI_INT_HUGE, which is past every range checked here. */
#define CLI_INT_HUGE 1000000000000000000LL
static bool cli_py_int(rt_str s, long long *out)
{
    size_t i = 0, end = s.len, ndigits = 0;
    bool neg = false;
    long long v = 0;
    while (i < end && cli_int_space(s.cp[i])) {
        i++;
    }
    while (end > i && cli_int_space(s.cp[end - 1])) {
        end--;
    }
    if (i < end && (s.cp[i] == '+' || s.cp[i] == '-')) {
        neg = s.cp[i] == '-';
        i++;
    }
    if (i >= end) {
        return false;
    }
    for (; i < end; i++) {
        int d = cli_decimal(s.cp[i]);
        if (s.cp[i] == '_' && ndigits > 0 && i + 1 < end && cli_decimal(s.cp[i + 1]) >= 0) {
            continue;
        }
        if (d < 0) {
            return false;
        }
        ndigits++;
        v = v > (CLI_INT_HUGE - 9) / 10 ? CLI_INT_HUGE : v * 10 + d;
    }
    if (ndigits > 4300) {
        return false;
    }
    *out = neg ? -v : v;
    return true;
}

/* timedelta(hours=h) is in range: -999999999 days .. 999999999 days 23:59:59.999999 */
#define CLI_MAX_HOURS (999999999LL * 24 + 23)
#define CLI_MIN_HOURS (-999999999LL * 24)

/* int(text[start:end] or 0) when or_zero, else int(text[start:end]). The fields are at most
 * four characters, so any int() result fits. */
static bool cli_date_field(rt_str text, int64_t start, int64_t end, bool or_zero, int *out)
{
    rt_str part = py_str_slice(text, start, end);
    long long v;
    if (part.len == 0 && or_zero) {
        *out = 0;
        return true;
    }
    if (!cli_py_int(part, &v)) {
        return false;
    }
    *out = (int)v;
    return true;
}

/* The HC_OVERRIDE branch of Calc._get_currency (calc/__init__.py); not tagged, so that
 * port_status.py keeps the engine's own port (calc.c) as the counterpart. */
static int HC_CALL cli_load_currency(void *ctx, hc_engine *engine)
{
    const cli *c = (const cli *)ctx;
    FILE *f = fopen(c->override_path, "rb");
    char *buf = NULL;
    size_t len = 0;
    size_t cap = 0;
    int st;
    if (f == NULL) {
        return 1;
    }
    for (;;) {
        size_t got;
        if (len == cap) {
            char *nbuf;
            cap = cap == 0 ? 65536 : cap * 2;
            nbuf = (char *)realloc(buf, cap);
            if (nbuf == NULL) {
                free(buf);
                fclose(f);
                return 1;
            }
            buf = nbuf;
        }
        got = fread(buf + len, 1, cap - len, f);
        len += got;
        if (got == 0) {
            break;
        }
    }
    st = ferror(f) ? HC_ERR_ARG : hc_set_currency_json(engine, buf, len);
    fclose(f);
    free(buf);
    return st == HC_OK ? 0 : 1;
}

/* Calc(): the environment's HC_DATE, HC_ZONE_OFFSET and HC_OVERRIDE, in the order of
 * Calc.__init__ (calc/__init__.py; not tagged, like cli_load_currency). */
static void cli_new_engine(cli *c)
{
    const char *date = getenv("HC_DATE");
    const char *zone = getenv("HC_ZONE_OFFSET");
    long long hours = 0;
    rt_str text;
    c->engine = hc_new(NULL);
    if (c->engine == NULL) {
        cli_fatal("cannot create the engine", NULL);
    }
    if (zone != NULL) {
        if (rt_str_from_utf8(&c->arena, zone, strlen(zone), &text) != PYX_OK) {
            cli_fatal("out of memory", NULL);
        }
        if (!cli_py_int(text, &hours)) {
            cli_fatal("HC_ZONE_OFFSET is not an integer", zone);
        }
        if (hours < CLI_MIN_HOURS || hours > CLI_MAX_HOURS) {
            cli_fatal("HC_ZONE_OFFSET is out of range", zone);
        }
        /* Beyond the C int range every utcnow overflows, in Python as with the clamped value
         * (INT_MAX hours is about 245,000 years); hc_ctypes clamps the same way */
        if (hours > 2147483647LL) {
            hours = 2147483647LL;
        } else if (hours < -2147483647LL - 1) {
            hours = -2147483647LL - 1;
        }
    }
    if (date != NULL) {
        int f[6];
        if (rt_str_from_utf8(&c->arena, date, strlen(date), &text) != PYX_OK) {
            cli_fatal("out of memory", NULL);
        }
        if (!cli_date_field(text, 0, 4, false, &f[0]) ||
            !cli_date_field(text, 5, 7, false, &f[1]) ||
            !cli_date_field(text, 8, 10, false, &f[2]) ||
            !cli_date_field(text, 11, 13, true, &f[3]) ||
            !cli_date_field(text, 14, 16, true, &f[4]) ||
            !cli_date_field(text, 17, 19, true, &f[5])) {
            cli_fatal("HC_DATE is not YYYY-MM-DD HH:MM:SS", date);
        }
        if (hc_set_date_override(c->engine, f[0], f[1], f[2], f[3], f[4], f[5], 0) != HC_OK) {
            cli_fatal("HC_DATE is not a valid date and time", date);
        }
    }
    if (hc_set_utc_zone_offset(c->engine, (int)hours) != HC_OK) {
        cli_fatal("HC_ZONE_OFFSET is out of range", zone);
    }
    c->override_path = getenv("HC_OVERRIDE");
    if (c->override_path != NULL) {
        if (hc_set_currency_provider(c->engine, cli_load_currency, c) != HC_OK) {
            cli_fatal("cannot install the currency provider", NULL);
        }
    }
    rt_arena_reset(&c->arena);
}

/* ---- main() --------------------------------------------------------------------------- */

typedef struct cli_special {
    const char *key;
    const char *desc;
    void (*fn)(cli *c);
} cli_special;

static void cli_show_help(cli *c);
static void cli_toggle_debug(cli *c);
static void cli_handle_comment(cli *c);

/* Sorted, as show_help lists them. */
static const cli_special CLI_SPECIAL[] = {
    {"#", "Ignore input comment line", cli_handle_comment},
    {".debug", "Enter or exit debug mode", cli_toggle_debug},
    {".help", "Show this help screen", cli_show_help},
};

/* py: human_calc.py main.<locals>.show_help @97903ad8 */
static void cli_show_help(cli *c)
{
    size_t width = 0;
    size_t i;
    RT_UNUSED(c);
    for (i = 0; i < RT_COUNTOF(CLI_SPECIAL); i++) {
        size_t n = strlen(CLI_SPECIAL[i].key);
        width = n > width ? n : width;
    }
    for (i = 0; i < RT_COUNTOF(CLI_SPECIAL); i++) {
        size_t k;
        cli_print(CLI_SPECIAL[i].key);
        for (k = strlen(CLI_SPECIAL[i].key); k < width; k++) {
            cli_print(" ");
        }
        cli_print(" = ");
        cli_print(CLI_SPECIAL[i].desc);
        cli_print("\n");
    }
}

/* py: human_calc.py main.<locals>.toggle_debug @3c61bb62 */
static void cli_toggle_debug(cli *c)
{
    int on = hc_get_debug(c->engine) ? 0 : 1;
    if (hc_set_debug(c->engine, on, cli_debug_line, NULL) != HC_OK) {
        cli_fatal("hc_set_debug failed", NULL);
    }
    cli_print(hc_get_debug(c->engine) ? "Debug mode enabled\n" : "Debug mode disabled\n");
}

/* py: human_calc.py main.<locals>.handle_comment @8c62cc32 */
static void cli_handle_comment(cli *c)
{
    RT_UNUSED(c);
}

/* special[value.strip().split(' ')[0]], or NULL */
static const cli_special *cli_find_special(rt_str value)
{
    static const uint32_t SPACE[] = {' '};
    rt_str word = py_str_strip(value, NULL, 0);
    int64_t space = py_str_find(word, rt_str_make(SPACE, 1), 0);
    size_t i;
    if (space >= 0) {
        word = py_str_slice(word, 0, space);
    }
    for (i = 0; i < RT_COUNTOF(CLI_SPECIAL); i++) {
        if (rt_str_eq_ascii(word, CLI_SPECIAL[i].key)) {
            return &CLI_SPECIAL[i];
        }
    }
    return NULL;
}

static bool cli_is_exit(cli *c, rt_str value)
{
    static const char *const EXIT[] = {"exit", "quit"};
    rt_str lower;
    if (py_str_lower(&c->arena, py_str_strip(value, NULL, 0), &lower) != PYX_OK) {
        cli_fatal("out of memory", NULL);
    }
    return rt_str_in_ascii(lower, EXIT, RT_COUNTOF(EXIT));
}

static void cli_run_line(cli *c, const char *value, size_t len)
{
    const char *result = NULL;
    size_t result_len = 0;
    int st = hc_calc(c->engine, value, len, &result, &result_len);
    if (st == HC_NONE) {
        cli_print("= <nothing>\n");
    } else if (st == HC_OK) {
        size_t start = 0;
        size_t i;
        for (i = 0; i <= result_len; i++) {
            if (i == result_len || result[i] == '\n') {
                cli_print("= ");
                cli_write(result + start, i - start);
                cli_print("\n");
                start = i + 1;
            }
        }
    } else if (st == HC_RAISED) {
        cli_fatal("an exception escaped Calc.calc()", hc_last_exception(c->engine));
    } else {
        fflush(stdout);
        fprintf(stderr, "hc: hc_calc failed (%d)\n", st);
    }
}

/* py: human_calc.py main @889f3ab6 */
static int cli_main(const char *test_value, bool debug)
{
    cli c;
    const char *rest = test_value;
    bool have_test = test_value != NULL;
    rt_memset(&c, 0, sizeof(c));
    rt_arena_init(&c.arena);
    cli_print("Human Calc:\n");
    cli_new_engine(&c);
    if (debug && hc_set_debug(c.engine, 1, cli_debug_line, NULL) != HC_OK) {
        cli_fatal("hc_set_debug failed", NULL);
    }

    for (;;) {
        const char *value;
        size_t len;
        rt_str text;
        const cli_special *sp;
        bool last = false;
        if (have_test) {
            const char *semi = strchr(rest, ';');
            value = rest;
            len = semi != NULL ? (size_t)(semi - rest) : strlen(rest);
            if (semi != NULL) {
                rest = semi + 1;
            } else {
                last = true;
            }
        } else if (!cli_input(&c.arena, &value, &len)) {
            value = "";
            len = 0;
        }
        if (have_test) {
            cli_print("> ");
            cli_write(value, len);
            cli_print("\n");
        }
        if (rt_str_from_utf8(&c.arena, value, len, &text) != PYX_OK) {
            cli_fatal("out of memory", NULL);
        }
        if (len == 0 || cli_is_exit(&c, text)) {
            break;
        }
        sp = cli_find_special(text);
        if (sp != NULL) {
            sp->fn(&c);
        } else {
            cli_run_line(&c, value, len);
        }
        rt_arena_reset(&c.arena);
        if (have_test && last) {
            break;
        }
    }

    cli_print("All done\n");
    fflush(stdout);
    hc_free(c.engine);
    rt_arena_destroy(&c.arena);
    return 0;
}

/* ---- arguments -------------------------------------------------------------------------- */

#if defined(_WIN32)
/* The arguments as UTF-8, from the wide command line (argv is in the ANSI code page). */
static char **cli_utf8_args(int *argc)
{
    int n = 0;
    int i;
    wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &n);
    char **out;
    if (w == NULL || n < 0) {
        return NULL;
    }
    out = (char **)calloc((size_t)n + 1, sizeof(char *));
    if (out == NULL) {
        LocalFree(w);
        return NULL;
    }
    for (i = 0; i < n; i++) {
        int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
        out[i] = len > 0 ? (char *)malloc((size_t)len) : NULL;
        if (out[i] == NULL ||
            WideCharToMultiByte(CP_UTF8, 0, w[i], -1, out[i], len, NULL, NULL) != len) {
            LocalFree(w);
            return NULL;
        }
    }
    LocalFree(w);
    *argc = n;
    return out;
}
#endif

static int cli_usage(void)
{
    static const char *const USAGE[][2] = {
        {"[nothing]", "Interactively run commands"},
        {"debug <x>", "Run a command with debug output"},
        {"run <x>", "Run a command"},
    };
    size_t width = 0;
    size_t i;
    for (i = 0; i < RT_COUNTOF(USAGE); i++) {
        size_t n = strlen(USAGE[i][0]);
        width = n > width ? n : width;
    }
    cli_print("Usage: \n");
    for (i = 0; i < RT_COUNTOF(USAGE); i++) {
        size_t k;
        cli_print("  ");
        cli_print(USAGE[i][0]);
        for (k = strlen(USAGE[i][0]); k < width; k++) {
            cli_print(" ");
        }
        cli_print(" - ");
        cli_print(USAGE[i][1]);
        cli_print("\n");
    }
    return 1;
}

/* " ".join(argv[2:]) */
static char *cli_join(int argc, char **argv)
{
    size_t total = 1;
    int i;
    char *s;
    char *p;
    for (i = 2; i < argc; i++) {
        total += strlen(argv[i]) + 1;
    }
    s = (char *)malloc(total);
    if (s == NULL) {
        cli_fatal("out of memory", NULL);
    }
    p = s;
    for (i = 2; i < argc; i++) {
        size_t n = strlen(argv[i]);
        if (i > 2) {
            *p++ = ' ';
        }
        rt_memcpy(p, argv[i], n);
        p += n;
    }
    *p = '\0';
    return s;
}

/* py: human_calc.py <module> @696a5cec */
int main(int argc, char **argv)
{
    static const char *const HELP[] = {"-h", "--help", "-?", "/?", "help"};
    size_t i;
    cli_io_init();
#if defined(_WIN32)
    {
        int wargc = 0;
        char **wargv = cli_utf8_args(&wargc);
        if (wargv != NULL) {
            argc = wargc;
            argv = wargv;
        }
    }
#endif
    if (argc > 1) {
        for (i = 0; i < RT_COUNTOF(HELP); i++) {
            if (strcmp(argv[1], HELP[i]) == 0) {
                fflush(stdout);
                return cli_usage();
            }
        }
    }
    if (argc > 2 && (strcmp(argv[1], "run") == 0 || strcmp(argv[1], "debug") == 0)) {
        char *test_value = cli_join(argc, argv);
        int rc = cli_main(test_value, strcmp(argv[1], "debug") == 0);
        free(test_value);
        return rc;
    }
    return cli_main(NULL, false);
}
