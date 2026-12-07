#include "snapshot/vssnap_json.h"

#include <stdio.h>
#include <string.h>

static void usage(FILE* out) {
    fputs("usage: snapdump <file.vssnap> [--chunk FOURCC]\n", out);
}

int main(int argc, char** argv) {
    if (argc != 2 && argc != 4) {
        usage(stderr);
        return 2;
    }
    const char* path = argv[1];
    const char* filter = NULL;
    if (argc == 4) {
        if (strcmp(argv[2], "--chunk") != 0) {
            usage(stderr);
            return 2;
        }
        filter = argv[3];
    }

    char error[512];
    if (!vssnap_json_dump_container(path, filter, stdout, error, sizeof(error))) {
        fprintf(stderr, "snapdump: %s\n", error[0] != '\0' ? error : "could not render container");
        return 1;
    }
    return 0;
}
