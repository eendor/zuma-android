#if defined(ZUMA_REVENGE) && !defined(REVENGE_NATIVE_PNG)
// Use the game's tested decoder unless native decoding is explicitly enabled.
#include "recomp_runtime.h"
int revenge_decode_png(Cpu *cpu) { (void)cpu; return 0; }
#elif defined(ZUMA_REVENGE)
#include "recomp_runtime.h"
#include "win32_abi.h"
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

// API 30 and up. Older phones and unknown image formats stay on the
// recompiled decoder. The guest retains ownership of both allocations.
int win32_translate_path(const char *, char *, size_t);
static int (*create_fd)(int,void **);
static void (*destroy_decoder)(void *);
static const void *(*header)(const void *);
static int32_t (*width_of)(const void *), (*height_of)(const void *);
static int (*straight_alpha)(void *,bool);
static int (*decode)(void *,void *,size_t,size_t);
static pthread_once_t init_once=PTHREAD_ONCE_INIT;
static void load_decoder(void) {
    void *lib=dlopen("libjnigraphics.so",RTLD_NOW|RTLD_LOCAL);
    if (!lib) return;
    create_fd=dlsym(lib,"AImageDecoder_createFromFd");
    destroy_decoder=dlsym(lib,"AImageDecoder_delete");
    header=dlsym(lib,"AImageDecoder_getHeaderInfo");
    width_of=dlsym(lib,"AImageDecoderHeaderInfo_getWidth");
    height_of=dlsym(lib,"AImageDecoderHeaderInfo_getHeight");
    straight_alpha=dlsym(lib,"AImageDecoder_setUnpremultipliedRequired");
    decode=dlsym(lib,"AImageDecoder_decodeImage");
}

int revenge_decode_png(Cpu *cpu) {
    pthread_once(&init_once,load_decoder);
    if (!create_fd || !destroy_decoder || !header || !width_of || !height_of || !straight_alpha || !decode) return 0;
    // MSVC string with a 16-byte small-string buffer at +4.
    uint32_t path=recomp_read32(0x9eea50)<16 ? 0x9eea3c : recomp_read32(0x9eea3c);
    char host[1024];
    if (!path || !win32_translate_path(guest_ptr(path),host,sizeof(host))) return 0;
    int fd=open(host,O_RDONLY|O_CLOEXEC);
    if (fd<0) return 0;
    void *decoder=NULL;
    uint32_t image=0;
    if (create_fd(fd,&decoder)==0) {
        const void *info=header(decoder);
        uint32_t w=width_of(info),h=height_of(info);
        if (w && h && w<=4096 && h<=4096 && !straight_alpha(decoder,true)) {
            uint32_t size=w*h*4;
            uint32_t *rgba=malloc(size);
            if (rgba && !decode(decoder,rgba,w*4,size)) {
                uint32_t pixels=recomp_call_guest(cpu,0x8ba3cb,1,&size);
                uint32_t bytes=16;
                if (pixels) image=recomp_call_guest(cpu,0x8ce667,1,&bytes);
                if (image) {
                    uint32_t *dst=guest_ptr(pixels);
                    for (uint32_t i=0;i<w*h;++i) {
                        uint32_t v=rgba[i];
                        dst[i]=(v&0xff00ff00u)|((v&255u)<<16)|((v>>16)&255u);
                    }
                    recomp_write32(image,0x98ccb8);
                    recomp_write32(image+4,w); recomp_write32(image+8,h);
                    recomp_write32(image+12,pixels);
                    static atomic_uint count;
                    unsigned n=atomic_fetch_add(&count,1)+1;
                    if (n==1 || n%100==0) __android_log_print(ANDROID_LOG_INFO,"zuma","Android decoded %u PNGs",n);
                } else if (pixels) recomp_call_guest(cpu,0x8cea17,1,&pixels);
            }
            free(rgba);
        }
        destroy_decoder(decoder);
    }
    close(fd);
    if (!image) return 0;
    return_cdecl(cpu,image);
    return 1;
}
#endif
