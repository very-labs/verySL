#include "vsl/vsl_c.h"

#include <stdio.h>
#include <string.h>

int main(void) {
    if (vsl_c_abi_version() != VSL_C_ABI_VERSION) {
        fprintf(stderr, "ABI version mismatch\n");
        return 1;
    }

    const char* src = "package /consumer/test\nAnswer : int32 = 42\n";
    VslOwnedBuf err = {NULL, 0};
    VslModel* m1 = vsl_model_parse_text(src, strlen(src), &err);
    if (!m1) {
        fprintf(stderr, "parse failed\n");
        vsl_free_buf(err);
        return 2;
    }

    VslOwnedBuf printed = vsl_model_print_text(m1);
    if (!printed.data || printed.len == 0) {
        fprintf(stderr, "print failed\n");
        vsl_model_destroy(m1);
        return 3;
    }

    VslModel* m2 = vsl_model_parse_text((const char*)printed.data, printed.len, &err);
    if (!m2) {
        fprintf(stderr, "reparse failed\n");
        vsl_free_buf(printed);
        vsl_model_destroy(m1);
        return 4;
    }

    uint64_t h1 = vsl_model_hash(m1);
    uint64_t h2 = vsl_model_hash(m2);
    vsl_free_buf(printed);
    vsl_model_destroy(m1);
    vsl_model_destroy(m2);

    if (h1 == 0 || h1 != h2) {
        fprintf(stderr, "Merkle hash mismatch after print/reparse roundtrip\n");
        return 5;
    }
    printf("vsl_c consumer test OK (ABI v%u, hash=%llu)\n",
           vsl_c_abi_version(), (unsigned long long)h1);
    return 0;
}
