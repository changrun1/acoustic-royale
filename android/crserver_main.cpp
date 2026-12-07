
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <string>

typedef void* hostfxr_handle;
struct hostfxr_initialize_parameters {
    size_t size;
    const char* host_path;
    const char* dotnet_root;
};
typedef int (*hostfxr_init_cli_fn)(int argc, const char** argv, const hostfxr_initialize_parameters* params, hostfxr_handle* handle);
typedef int (*hostfxr_run_app_fn)(hostfxr_handle handle);
typedef int (*hostfxr_close_fn)(hostfxr_handle handle);

int main(int argc, const char** argv) {
    // Usage: libcrserver.so <native_lib_dir> <ClashRoyale.dll> [--role ...]
    if (argc < 3) { fprintf(stderr, "Usage: %s <lib_dir> <app.dll> [args...]\n", argv[0]); return 1; }
    std::string lib_dir = argv[1];
    std::string fxr_path = lib_dir + "/libhostfxr.so";
    void* lib = dlopen(fxr_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!lib) { fprintf(stderr, "dlopen(%s) failed: %s\n", fxr_path.c_str(), dlerror()); return 2; }
    auto init_fn = (hostfxr_init_cli_fn)dlsym(lib, "hostfxr_initialize_for_dotnet_command_line");
    auto run_fn  = (hostfxr_run_app_fn)dlsym(lib, "hostfxr_run_app");
    auto close_fn = (hostfxr_close_fn)dlsym(lib, "hostfxr_close");
    if (!init_fn || !run_fn || !close_fn) { fprintf(stderr, "dlsym hostfxr failed\n"); return 3; }

    hostfxr_initialize_parameters params{};
    params.size = sizeof(params);
    params.host_path = argv[0];
    params.dotnet_root = lib_dir.c_str();

    hostfxr_handle h = nullptr;
    int rc = init_fn(argc - 2, argv + 2, &params, &h);
    if (rc != 0 || !h) { fprintf(stderr, "hostfxr_init failed: 0x%x\n", rc); return 4; }
    rc = run_fn(h);
    close_fn(h);
    return rc;
}
