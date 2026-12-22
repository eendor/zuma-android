// Standalone Android renderer check. Run with no arguments for the device's
// default format or pass rgba to exercise the fallback. No game data needed.
#include <media/NdkImageReader.h>
#include <android/hardware_buffer.h>
#include "zvk.c"
int main(int argc, char **argv) {
    AImageReader *reader = NULL;
    ANativeWindow *window = NULL;
    if (AImageReader_newWithUsage(1280, 720, AIMAGE_FORMAT_RGBA_8888,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4, &reader) != AMEDIA_OK) return 2;
    if (AImageReader_getWindow(reader,&window) != AMEDIA_OK) return 3;
    zvk_set_window(window);
    if (argc>1 && !strcmp(argv[1],"rgba")) g_format=VK_FORMAT_R8G8B8A8_UNORM;
#ifdef ZUMA_REVENGE
    zvk_set_logical_size(800,600);
#else
    zvk_set_logical_size(640,480);
#endif
    uint32_t *data=malloc(2048*1024*4);
    for(int i=0;i<2048*1024;i++) data[i]=0xffc82615;
    ZvkTexture *tex=zvk_texture_create(2048,1024);
    zvk_texture_upload(tex,data);
    ZvkState state={.texture=tex,.topology=ZVK_STRIP};
    ZvkVertex v[]={{0,0,0,0,0xffffffff},{0,400,0,1,0xffffffff},{400,0,1,0,0xffffffff},{400,400,1,1,0xffffffff}};
    for(int i=0;i<12;i++) {
        zvk_clear(NULL,0xff000000);
        zvk_draw(&state,v,4);
        zvk_set_original_aspect(i >= 3 && i < 9);
        if (i == 6) {
#ifdef ZUMA_REVENGE
            float u = 109.f/2048, t = 94.f/1024;
#else
            float u = 108.f/2048, t = 108.f/1024;
#endif
            float x = g_width/4.f, y = g_height/2.f;
            ZvkVertex frog[] = {{x-54,y-54,0,0,~0u},{x-54,y+54,0,t,~0u},
                                {x+54,y-54,u,0,~0u},{x+54,y+54,u,t,~0u}};
            zvk_draw(&state,frog,4);
        }
        zvk_present();
        int32_t gx, gy;
        zvk_window_to_logical(400,360,&gx,&gy);
        int expected = i >= 3 && i < 9 ? g_width/4 : g_width*5/16;
        if (gx != expected || gy != g_height/2) return 8;
        if (zvk_on_frog(400,360) != (i == 6) || zvk_on_frog(640,360)) return 9;
        if (!g_swapchain) return 4;
        AImage *frame=NULL;
        for(int k=0;k<100 && !frame;k++) {
            usleep(2000);
            AImageReader_acquireLatestImage(reader,&frame);
        }
        if (!frame) return 5;
        AImage_delete(frame);
        if (i==4) { zvk_set_window(NULL); zvk_set_window(window); }
    }
    zvk_readback(data);
    printf("%ux%u format=%d buffers=%u texture=%08x ",g_width,g_height,g_format,g_swap_count,data[g_width*100+100]);
    if(data[g_width*100+100]!=0xffc82615) return 6;
    state.texture=NULL;
    for(int i=0;i<4;i++) v[i].argb=0xff11ab46;
    zvk_draw(&state,v,4); zvk_readback(data);
    printf("vertex=%08x\n",data[g_width*100+100]);
    if(data[g_width*100+100]!=0xff11ab46) return 7;
    zvk_texture_destroy(tex);
    zvk_set_window(NULL);
    AImageReader_delete(reader);
    return 0;
}
