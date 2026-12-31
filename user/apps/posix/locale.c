// FILE: user/apps/posix/locale.c
// locale: get locale-specific information (POSIX)
//
// usage: locale [-a | -m]
//        locale [-ck] name...
// Without arguments, prints LANG, each LC_ category's value (in quotes when it comes from LANG
// or LC_ALL rather than its own variable), and LC_ALL. -a lists the locales that can be named:
// C, POSIX, C.UTF-8, and the locale files in each directory of MUSL_LOCPATH (where localedef
// puts them). -m lists the charmaps, which on vOS is UTF-8 alone. Each name is a category
// (LC_TIME, ...) for all of its keywords, or a keyword (decimal_point, d_t_fmt, yesexpr, ...);
// -k prints keyword="value" and -c prints the category's name first.

#include <dirent.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum kind { STR, LIST, NUM, GROUP };

struct keyword {
    const char *name;
    int category;
    enum kind kind;
    int item;  // nl_item, the first of a list
    int count; // entries of a list
    size_t field; // offset into struct lconv for localeconv() values, or -1
};

#define LC(f) offsetof(struct lconv, f)
#define NOLC ((size_t)-1)

static const struct keyword keywords[] = {
    {"charmap", LC_CTYPE, STR, CODESET, 1, NOLC},
    {"decimal_point", LC_NUMERIC, STR, 0, 1, LC(decimal_point)},
    {"thousands_sep", LC_NUMERIC, STR, 0, 1, LC(thousands_sep)},
    {"grouping", LC_NUMERIC, GROUP, 0, 1, LC(grouping)},
    {"int_curr_symbol", LC_MONETARY, STR, 0, 1, LC(int_curr_symbol)},
    {"currency_symbol", LC_MONETARY, STR, 0, 1, LC(currency_symbol)},
    {"mon_decimal_point", LC_MONETARY, STR, 0, 1, LC(mon_decimal_point)},
    {"mon_thousands_sep", LC_MONETARY, STR, 0, 1, LC(mon_thousands_sep)},
    {"mon_grouping", LC_MONETARY, GROUP, 0, 1, LC(mon_grouping)},
    {"positive_sign", LC_MONETARY, STR, 0, 1, LC(positive_sign)},
    {"negative_sign", LC_MONETARY, STR, 0, 1, LC(negative_sign)},
    {"int_frac_digits", LC_MONETARY, NUM, 0, 1, LC(int_frac_digits)},
    {"frac_digits", LC_MONETARY, NUM, 0, 1, LC(frac_digits)},
    {"p_cs_precedes", LC_MONETARY, NUM, 0, 1, LC(p_cs_precedes)},
    {"p_sep_by_space", LC_MONETARY, NUM, 0, 1, LC(p_sep_by_space)},
    {"n_cs_precedes", LC_MONETARY, NUM, 0, 1, LC(n_cs_precedes)},
    {"n_sep_by_space", LC_MONETARY, NUM, 0, 1, LC(n_sep_by_space)},
    {"p_sign_posn", LC_MONETARY, NUM, 0, 1, LC(p_sign_posn)},
    {"n_sign_posn", LC_MONETARY, NUM, 0, 1, LC(n_sign_posn)},
    {"int_p_cs_precedes", LC_MONETARY, NUM, 0, 1, LC(int_p_cs_precedes)},
    {"int_p_sep_by_space", LC_MONETARY, NUM, 0, 1, LC(int_p_sep_by_space)},
    {"int_n_cs_precedes", LC_MONETARY, NUM, 0, 1, LC(int_n_cs_precedes)},
    {"int_n_sep_by_space", LC_MONETARY, NUM, 0, 1, LC(int_n_sep_by_space)},
    {"int_p_sign_posn", LC_MONETARY, NUM, 0, 1, LC(int_p_sign_posn)},
    {"int_n_sign_posn", LC_MONETARY, NUM, 0, 1, LC(int_n_sign_posn)},
    {"abday", LC_TIME, LIST, ABDAY_1, 7, NOLC},
    {"day", LC_TIME, LIST, DAY_1, 7, NOLC},
    {"abmon", LC_TIME, LIST, ABMON_1, 12, NOLC},
    {"mon", LC_TIME, LIST, MON_1, 12, NOLC},
    {"d_t_fmt", LC_TIME, STR, D_T_FMT, 1, NOLC},
    {"d_fmt", LC_TIME, STR, D_FMT, 1, NOLC},
    {"t_fmt", LC_TIME, STR, T_FMT, 1, NOLC},
    {"am_pm", LC_TIME, LIST, AM_STR, 2, NOLC},
    {"t_fmt_ampm", LC_TIME, STR, T_FMT_AMPM, 1, NOLC},
    {"era", LC_TIME, STR, ERA, 1, NOLC},
    {"era_d_fmt", LC_TIME, STR, ERA_D_FMT, 1, NOLC},
    {"alt_digits", LC_TIME, STR, ALT_DIGITS, 1, NOLC},
    {"era_t_fmt", LC_TIME, STR, ERA_T_FMT, 1, NOLC},
    {"era_d_t_fmt", LC_TIME, STR, ERA_D_T_FMT, 1, NOLC},
    {"yesexpr", LC_MESSAGES, STR, YESEXPR, 1, NOLC},
    {"noexpr", LC_MESSAGES, STR, NOEXPR, 1, NOLC},
    {NULL, 0, 0, 0, 0, 0},
};

static const struct {
    const char *name;
    int category;
} categories[] = {
    {"LC_CTYPE", LC_CTYPE},       {"LC_COLLATE", LC_COLLATE},   {"LC_TIME", LC_TIME},
    {"LC_NUMERIC", LC_NUMERIC},   {"LC_MONETARY", LC_MONETARY}, {"LC_MESSAGES", LC_MESSAGES},
    {NULL, 0},
};

static int cflag, kflag;

static const char *category_name(int cat) {
    for (int i = 0; categories[i].name; i++)
        if (categories[i].category == cat) return categories[i].name;
    return "";
}

static void put_quoted(const char *s) {
    putchar('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') putchar('\\');
        putchar(*s);
    }
    putchar('"');
}

static void show(const struct keyword *k) {
    if (kflag) printf("%s=", k->name);
    struct lconv *lc = localeconv();
    switch (k->kind) {
    case STR: {
        const char *v = k->field != NOLC ? *(char **)((char *)lc + k->field) : nl_langinfo((nl_item)k->item);
        if (kflag) put_quoted(v);
        else fputs(v, stdout);
        break;
    }
    case LIST:
        if (kflag) putchar('"');
        for (int i = 0; i < k->count; i++) {
            if (i) putchar(';');
            fputs(nl_langinfo((nl_item)(k->item + i)), stdout);
        }
        if (kflag) putchar('"');
        break;
    case NUM:
        printf("%d", *(char *)((char *)lc + k->field) == CHAR_MAX ? -1 : *(char *)((char *)lc + k->field));
        break;
    case GROUP: {
        const char *g = *(char **)((char *)lc + k->field);
        if (!*g) {
            printf("-1");
            break;
        }
        for (int i = 0; g[i]; i++) printf("%s%d", i ? ";" : "", g[i] == CHAR_MAX ? -1 : g[i]);
        break;
    }
    }
    putchar('\n');
}

static void list_locales(void) {
    puts("C");
    puts("C.UTF-8");
    puts("POSIX");
    const char *path = getenv("MUSL_LOCPATH");
    if (!path) return;
    char *dirs = strdup(path);
    for (char *d = strtok(dirs, ":"); d; d = strtok(NULL, ":")) {
        DIR *dir = opendir(d);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            if (e->d_name[0] == '.') continue;
            char full[PATH_MAX];
            struct stat st;
            snprintf(full, sizeof full, "%s/%s", d, e->d_name);
            if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) puts(e->d_name);
        }
        closedir(dir);
    }
    free(dirs);
}

static void show_settings(void) {
    const char *lang = getenv("LANG"), *all = getenv("LC_ALL");
    if (all && !*all) all = NULL;
    printf("LANG=%s\n", lang ? lang : "");
    for (int i = 0; categories[i].name; i++) {
        const char *own = getenv(categories[i].name);
        if (own && *own && !all) {
            printf("%s=%s\n", categories[i].name, own);
        } else {
            /* the implied value comes from LC_ALL or LANG; musl names
               categories it has no data for "C", which is not what was set */
            printf("%s=", categories[i].name);
            put_quoted(all ? all : (lang && *lang ? lang : "POSIX"));
            putchar('\n');
        }
    }
    printf("LC_ALL=%s\n", all ? all : "");
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    int aflag = 0, mflag = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'a': aflag = 1; break;
            case 'm': mflag = 1; break;
            case 'c': cflag = 1; break;
            case 'k': kflag = 1; break;
            default:
                fprintf(stderr, "usage: locale [-a | -m]\n       locale [-ck] name...\n");
                return 1;
            }
        }
    }
    if (aflag) {
        list_locales();
        return fflush(stdout) ? 1 : 0;
    }
    if (mflag) {
        puts("UTF-8");
        return fflush(stdout) ? 1 : 0;
    }
    if (i >= argc) {
        show_settings();
        return fflush(stdout) ? 1 : 0;
    }
    int status = 0;
    for (; i < argc; i++) {
        int cat = -1;
        for (int c = 0; categories[c].name; c++)
            if (strcmp(categories[c].name, argv[i]) == 0) cat = categories[c].category;
        if (cat >= 0) {
            if (cflag) puts(argv[i]);
            for (const struct keyword *k = keywords; k->name; k++)
                if (k->category == cat) show(k);
            continue;
        }
        const struct keyword *k = keywords;
        while (k->name && strcmp(k->name, argv[i]) != 0) k++;
        if (!k->name) {
            fprintf(stderr, "locale: %s: unknown name\n", argv[i]);
            status = 1;
            continue;
        }
        if (cflag) puts(category_name(k->category));
        show(k);
    }
    if (fflush(stdout) != 0) return 1;
    return status;
}
