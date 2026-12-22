#include <vsl/runtime/runtime.h>
#include <string.h>
#include <stdio.h>
int main(int argc, char** argv) {
#ifdef VSL_RUNTIME_PROBE
    extern int measure_runtime(const char*, const char*);
    if (argc == 4 && !strcmp(argv[2], "measure")) return measure_runtime(argv[1], argv[3]);
#endif
    if (argc < 3) return 2;
    VslRuntime* h = vsl_runtime_open(argv[1], argc == 4 ? argv[3] : NULL);
    if (!h) return 1;
    size_t size = 0;
    const uint8_t* p = vsl_runtime_bytes(h, &size);
    int ok = p && size > 16 && !memcmp(p, argv[2], 4);
    if (!strcmp(argv[2], "VSLB")) {
        ok = ok && vsl_runtime_entry_count(h) && !vsl_runtime_command_count(h);
        ok = ok && !vsl_runtime_find(h, "missing", 7);
        if (!vsl_runtime_find(h, "/doc/A", 6)) { puts("missing /doc/A"); ok = 0; }
    } else ok = ok && vsl_runtime_command_count(h) && !vsl_runtime_entry_count(h);
    vsl_runtime_close(h);
    return ok ? 0 : 3;
}
