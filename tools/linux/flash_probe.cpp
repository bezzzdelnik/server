// Standalone probe for the Linux Flash NPAPI host.
// Build on Ubuntu after installing libx11-dev and zlib1g-dev:
//   g++ -std=c++17 -O2 -DXP_UNIX -DMOZ_X11 tools/linux/flash_probe.cpp \
//     src/modules/flash/producer/flash_npapi_host.cpp \
//     -I src -I src/modules/flash -I third_party/adobe-flash-linux/npapi-sdk \
//     -ldl -lX11 -lz -o flash_probe
//
// The probe is intentionally thin: the CasparCG module is the real host.
// This file exists so the build agent can confirm that libflashplayer.so
// loads before compiling the whole server.

#include <dlfcn.h>
#include <iostream>

int main(int argc, char** argv)
{
    const char* path = argc > 1 ? argv[1] : "third_party/adobe-flash-linux/npapi/libflashplayer.so";
    void* handle     = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::cerr << "dlopen failed: " << dlerror() << std::endl;
        return 1;
    }

    auto initialize = dlsym(handle, "NP_Initialize");
    auto shutdown   = dlsym(handle, "NP_Shutdown");
    auto mime       = dlsym(handle, "NP_GetMIMEDescription");
    if (!initialize || !shutdown || !mime) {
        std::cerr << "NPAPI entry points missing" << std::endl;
        return 2;
    }

    using mime_fn = const char* (*)();
    std::cout << "Loaded " << path << std::endl;
    std::cout << "MIME: " << reinterpret_cast<mime_fn>(mime)() << std::endl;
    dlclose(handle);
    return 0;
}
