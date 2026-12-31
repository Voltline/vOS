// FILE: user/apps/posix/liby.c
// liby.a: the yacc library of POSIX, linked with -l y
//
// main() calls yyparse() after setlocale(LC_ALL, ""), and its result is the exit status;
// yyerror() writes its message and a newline to standard error. A program may define either
// one itself, and then the library's is not used.

#include <locale.h>
#include <stdio.h>

int yyparse(void);

__attribute__((weak)) int yyerror(const char *msg) {
    fprintf(stderr, "%s\n", msg);
    return 0;
}

__attribute__((weak)) int main(void) {
    setlocale(LC_ALL, "");
    return yyparse();
}
