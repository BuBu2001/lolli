#include "lolli.h"
#include <stdio.h>
#include <string.h>

#define VERSION "0.5.0"

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: lolli <file.lolli>\n");
        fprintf(stderr, "       lolli -e \"<code>\"\n");
        fprintf(stderr, "       lolli --help\n");
        return 1;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
        printf("LoLLI version %s\n", VERSION);
        return 0;
    }

    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        printf("LoLLI - Little Operations Logic Language Interface\n\n");
        printf("Использование:\n");
        printf("  lolli <file.lolli>   Запустить скрипт\n");
        printf("  lolli -e \"<code>\"    Выполнить код из строки\n");
        printf("  lolli --version      Показать версию\n");
        printf("  lolli --help         Показать эту справку\n");
        return 0;
    }

    if (strcmp(argv[1], "-e") == 0) {
        if (argc < 3) {
            fprintf(stderr, "lolli: -e требует аргумент (код в кавычках)\n");
            return 1;
        }
        return lolli_run_source(argv[2], "-e");
    }

    return lolli_run_file(argv[1]);
}