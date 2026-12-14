// Direct3D 8 fixed-function sprite path over the shared Vulkan renderer.
static ComClass api8, device8, texture8, surface8;
static uint32_t fvf8 = 0x144, back8, depth8;
typedef struct { uint32_t data,size,format; } Buffer8;
static ComClass buffer8;
static uint32_t stream8, stride8, indices8, base8;
static void free_buffer8(void *impl,uint32_t object) {
    Buffer8 *b=impl;
    guest_free(b->data);
    free(b);
}
COM_METHOD(D8,Buffer) {
    Buffer8 *b=calloc(1,sizeof(*b));
    b->size=ARG32(1); b->format=ARG32(3); b->data=guest_alloc(b->size);
    uint32_t obj=b->data?com_new(&buffer8,b):0;
    if (!obj) free_buffer8(b,0);
    recomp_write32(ARG32(5),obj); return_stdcall(cpu,obj?0:E_OUTOFMEMORY,6);
}
COM_METHOD(D8,LockBuffer) {
    Buffer8 *b=com_impl(ARG32(0),&buffer8);
    uint32_t off=ARG32(1);
    if (off>b->size || ARG32(2)>b->size-off) { return_stdcall(cpu,E_FAIL,5); return; }
    recomp_write32(ARG32(3),b->data+off); return_stdcall(cpu,0,5);
}
COM_METHOD(D8,Stream) {
    if (!ARG32(1)) { stream8=ARG32(2); stride8=ARG32(3); }
    return_stdcall(cpu,0,4);
}
COM_METHOD(D8,Indices) { indices8=ARG32(1); base8=ARG32(2); return_stdcall(cpu,0,3); }
static uint32_t vertex_count8(uint32_t type,uint32_t n) {
    return type==4?n*3:type==2?n*2:type==3?n+1:n+2;
}
COM_METHOD(D8,Draw) {
    Buffer8 *b=com_impl(stream8,&buffer8);
    uint32_t count=vertex_count8(ARG32(1),ARG32(3));
    if (b && stride8 && (uint64_t)ARG32(2)+count <= b->size/stride8)
        draw(ARG32(1),fvf8,b->data+ARG32(2)*stride8,count);
    return_stdcall(cpu,0,4);
}
COM_METHOD(D8,Indexed) {
    Buffer8 *vb=com_impl(stream8,&buffer8), *ib=com_impl(indices8,&buffer8);
    uint32_t count=vertex_count8(ARG32(1),ARG32(5));
    uint32_t step=ib && ib->format==102?4:2;
    if (!vb || !ib || !stride8 || stride8>256 || count>65536 || (uint64_t)ARG32(4)+count>ib->size/step) {
        return_stdcall(cpu,E_FAIL,6); return;
    }
    uint32_t tmp=guest_alloc(count*stride8);
    if (!tmp) { return_stdcall(cpu,E_OUTOFMEMORY,6); return; }
    for (uint32_t i=0;i<count;i++) {
        uint32_t p=ib->data+(ARG32(4)+i)*step;
        uint32_t v=base8+(step==2?recomp_read16(p):recomp_read32(p));
        if (v>=vb->size/stride8) { guest_free(tmp); return_stdcall(cpu,E_FAIL,6); return; }
        memcpy(guest_ptr(tmp+i*stride8),guest_ptr(vb->data+v*stride8),stride8);
    }
    draw(ARG32(1),fvf8,tmp,count); guest_free(tmp);
    return_stdcall(cpu,0,6);
}
static void mode8(uint32_t out) {
    uint32_t mode[] = {g_mode.width, g_mode.height, 60, 22};
    memcpy(guest_ptr(out), mode, sizeof(mode));
}
static void caps8(uint32_t out) {
    uint32_t caps[53] = {
        [0]=1, [3]=0x20000000, [5]=0x80000001, [7]=0x18000,
        [8]=0x70, [9]=0x10001, [10]=255, [11]=0x7ff, [12]=0x7ff,
        [13]=255, [14]=0xc0008, [15]=0x45, [16]=0x03000300,
        [19]=5, [22]=2048, [23]=2048, [25]=2048, [26]=2048, [27]=1,
        [35]=8, [36]=0x4f, [37]=1, [38]=1, [45]=65535, [46]=65535,
        [47]=1, [48]=256
    };
    memcpy(guest_ptr(out), caps, sizeof(caps));
}
#define D8RET(fn,val,n) COM_METHOD(D8,fn) { return_stdcall(cpu,val,n); }
D8RET(One,1,1)
D8RET(Memory,256u<<20,1)
D8RET(Ok1,0,1)
D8RET(Ok2,0,2)
D8RET(Ok3,0,3)
D8RET(Ok4,0,4)
D8RET(Ok6,0,6)
D8RET(One2,1,2)
COM_METHOD(D8,Identifier) {
    char *id = guest_ptr(ARG32(3));
    memset(id, 0, 1068);
    strcpy(id, "nvidia-compatible vulkan"); strcpy(id+512, "nvidia-compatible Vulkan");
    return_stdcall(cpu, 0, 4);
}
COM_METHOD(D8,Enum) { if (!ARG32(2)) mode8(ARG32(3)); return_stdcall(cpu, ARG32(2)?E_FAIL:0, 4); }
COM_METHOD(D8,Display) { mode8(ARG32(2)); return_stdcall(cpu,0,3); }
COM_METHOD(D8,Mode) { mode8(ARG32(1)); return_stdcall(cpu,0,2); }
COM_METHOD(D8,Caps) { caps8(ARG32(3)); return_stdcall(cpu,0,4); }
COM_METHOD(D8,DeviceCaps) { caps8(ARG32(1)); return_stdcall(cpu,0,2); }
static const Format *format8(uint32_t f) {
    switch (f) {
        case 21: return &kA8R8G8B8;
        case 22: return &kX8R8G8B8;
        case 23: return &kR5G6B5;
        case 26: return &kA4R4G4B4;
        default: return NULL;
    }
}
COM_METHOD(D8,CheckFormat) { return_stdcall(cpu,format8(ARG32(6))?0:E_FAIL,7); }
static void drop8(void *impl, uint32_t obj) {
    (void)obj;
    Surface *s = impl;
    com_release(s->object);
}
static uint32_t new8(ComClass *cls, uint32_t w, uint32_t h, uint32_t fmt) {
    const Format *format = format8(fmt);
    Surface *s = format ? surface_new(w,h,0,*format) : NULL;
    return s ? com_new(cls,s) : 0;
}
COM_METHOD(D8,Create) {
    uint32_t params = ARG32(5), w = recomp_read32(params), h = recomp_read32(params+4);
    if (w && h && w <= 2048 && h <= 2048) { g_mode.width=w; g_mode.height=h; }
    zvk_set_logical_size(g_mode.width,g_mode.height);
    g_gpu_owns_screen = true;
    g_device.viewport[2]=g_mode.width; g_device.viewport[3]=g_mode.height;
    back8 = new8(&surface8,g_mode.width,g_mode.height,22);
    uint32_t dev = com_new(&device8,&g_device);
    recomp_write32(ARG32(6),dev);
    LOG("Direct3D 8 Vulkan device %ux%u",g_mode.width,g_mode.height);
    return_stdcall(cpu,dev?0:E_FAIL,7);
}
COM_METHOD(D8,Present) { zvk_present(); return_stdcall(cpu,0,5); }
COM_METHOD(D8,Back) { com_add_ref(back8); recomp_write32(ARG32(3),back8); return_stdcall(cpu,0,4); }
COM_METHOD(D8,Target) { com_add_ref(back8); recomp_write32(ARG32(1),back8); return_stdcall(cpu,0,2); }
COM_METHOD(D8,Texture) {
    uint32_t t = new8(&texture8,ARG32(1),ARG32(2),ARG32(5));
    recomp_write32(ARG32(7),t); return_stdcall(cpu,t?0:E_FAIL,8);
}
COM_METHOD(D8,Image) {
    uint32_t t = new8(&surface8,ARG32(1),ARG32(2),ARG32(3));
    recomp_write32(ARG32(4),t); return_stdcall(cpu,t?0:E_FAIL,5);
}
COM_METHOD(D8,Depth) {
    // The 2D renderer orders sprites explicitly. Keep a lifetime-managed
    // surface for its optional D16 attachment.
    uint32_t t = new8(&surface8,ARG32(1),ARG32(2),23);
    if (depth8) com_release(depth8);
    depth8=t;
    if (t) com_add_ref(t);
    recomp_write32(ARG32(5),t); return_stdcall(cpu,t?0:E_FAIL,6);
}
COM_METHOD(D8,GetDepth) {
    if (depth8) com_add_ref(depth8);
    recomp_write32(ARG32(1),depth8); return_stdcall(cpu,depth8?0:E_FAIL,2);
}
COM_METHOD(D8,Level) {
    Surface *s = com_impl(ARG32(0),&texture8);
    com_add_ref(s->object);
    recomp_write32(ARG32(2),com_new(&surface8,s)); return_stdcall(cpu,0,3);
}
static void desc8(Cpu *cpu,unsigned pos) {
    Surface *s = com_impl(ARG32(0),NULL);
    uint32_t fmt = s->format.bits==32 ? (s->format.a?21:22) : (s->format.a?26:23);
    uint32_t desc[]={fmt,1,0,1,s->height*s->pitch,0,s->width,s->height};
    memcpy(guest_ptr(ARG32(pos)),desc,sizeof(desc)); return_stdcall(cpu,0,pos+1);
}
COM_METHOD(D8,Desc) { desc8(cpu,1); }
COM_METHOD(D8,LevelDesc) { desc8(cpu,2); }
static void lock8(Cpu *cpu,unsigned pos) {
    Surface *s = com_impl(ARG32(0),NULL);
    uint32_t out=ARG32(pos), rect=ARG32(pos+1), offset=0;
    if (rect) offset=recomp_read32(rect+4)*s->pitch+recomp_read32(rect)*(s->format.bits/8);
    if (ARG32(0)==back8) zvk_readback(guest_ptr(s->pixels));
    recomp_write32(out,s->pitch); recomp_write32(out+4,s->pixels+offset);
    s->dirty=true;
    return_stdcall(cpu,0,pos+3);
}
COM_METHOD(D8,Lock) { lock8(cpu,1); }
COM_METHOD(D8,LockLevel) { lock8(cpu,2); }
COM_METHOD(D8,Bind) {
    if (!ARG32(1)) g_device.texture = com_impl(ARG32(2),&texture8);
    return_stdcall(cpu,0,3);
}
COM_METHOD(D8,Update) {
    Surface *a=com_impl(ARG32(1),&texture8), *b=com_impl(ARG32(2),&texture8);
    if (!a || !b) { return_stdcall(cpu,E_FAIL,3); return; }
    blit(b,(Rect){0,0,b->width,b->height},a,(Rect){0,0,a->width,a->height},false);
    b->dirty=true;
    return_stdcall(cpu,0,3);
}
COM_METHOD(D8,Copy) {
    Surface *a=com_impl(ARG32(1),&surface8), *b=com_impl(ARG32(4),&surface8);
    if (!a || !b) { return_stdcall(cpu,E_FAIL,6); return; }
    if (ARG32(1)==back8) zvk_readback(guest_ptr(a->pixels));
    uint32_t count=ARG32(3)?ARG32(3):1;
    for (unsigned i=0;i<count;i++) {
        Rect r={0,0,a->width,a->height};
        if (ARG32(2)) memcpy(&r,guest_ptr(ARG32(2)+16*i),16);
        int32_t x=0,y=0;
        if (ARG32(5)) { x=recomp_read32(ARG32(5)+8*i); y=recomp_read32(ARG32(5)+8*i+4); }
        blit(b,(Rect){x,y,x+r.r-r.l,y+r.b-r.t},a,r,false);
    }
    b->dirty=true;
    if (ARG32(4)==back8) { g_screen=b; g_gpu_owns_screen=false; gpu_takes_screen(); }
    return_stdcall(cpu,0,6);
}
COM_METHOD(D8,VertexShader) { fvf8=ARG32(1); return_stdcall(cpu,0,2); }
COM_METHOD(D8,DrawUP) {
    uint32_t type=ARG32(1), n=ARG32(2);
    uint32_t count=type==4?n*3:type==2?n*2:type==3?n+1:n+2;
    draw(type,fvf8,ARG32(3),count);
    return_stdcall(cpu,0,5);
}
static RecompFn api8ops[16],dev8ops[97],tex8ops[19],surf8ops[11];
static void setup8(ComClass *cls,const char *name,RecompFn *ops,unsigned count) {
    ops[0]=com_QueryInterface; ops[1]=com_AddRef; ops[2]=com_Release;
    *cls=(ComClass){name,ops,count,no_iids,cls==&texture8||cls==&surface8?drop8:nothing_destroy,0};
}
WIN32_IMPORT(d3d8, Direct3DCreate8) {
    if (!api8.methods) {
        static RecompFn bufops[14];
        setup8(&buffer8,"IDirect3DBuffer8",bufops,14);
        buffer8.destroy=free_buffer8;
        bufops[11]=D8_LockBuffer; bufops[12]=D8_Ok1;
        setup8(&api8,"IDirect3D8",api8ops,16);
        setup8(&device8,"IDirect3DDevice8",dev8ops,97);
        setup8(&texture8,"IDirect3DTexture8",tex8ops,19);
        setup8(&surface8,"IDirect3DSurface8",surf8ops,11);
        api8ops[4]=D8_One; api8ops[5]=D8_Identifier; api8ops[6]=D8_One2;
        api8ops[7]=D8_Enum; api8ops[8]=D8_Display; api8ops[9]=D8_Ok6;
        api8ops[10]=D8_CheckFormat; api8ops[11]=D8_Ok6; api8ops[12]=D8_Ok6;
        api8ops[13]=D8_Caps; api8ops[15]=D8_Create;
        dev8ops[3]=D8_Ok1; dev8ops[4]=D8_Memory; dev8ops[5]=D8_Ok2;
        dev8ops[7]=D8_DeviceCaps; dev8ops[8]=D8_Mode; dev8ops[14]=D8_Ok2;
        dev8ops[15]=D8_Present; dev8ops[16]=D8_Back; dev8ops[20]=D8_Texture;
        dev8ops[23]=dev8ops[24]=D8_Buffer;
        dev8ops[70]=D8_Draw; dev8ops[71]=D8_Indexed;
        dev8ops[83]=D8_Stream; dev8ops[85]=D8_Indices;
        dev8ops[26]=D8_Depth; dev8ops[27]=D8_Image; dev8ops[31]=D8_Ok3; dev8ops[32]=D8_Target;
        dev8ops[28]=D8_Copy; dev8ops[29]=D8_Update; dev8ops[33]=D8_GetDepth;
        dev8ops[34]=Device_BeginScene; dev8ops[35]=Device_EndScene; dev8ops[36]=Device_Clear;
        dev8ops[37]=D8_Ok3; dev8ops[40]=Device_SetViewport; dev8ops[41]=Device_GetViewport;
        dev8ops[50]=Device_SetRenderState; dev8ops[51]=Device_GetRenderState;
        dev8ops[61]=D8_Bind; dev8ops[62]=Device_GetTextureStageState;
        dev8ops[63]=Device_SetTextureStageState; dev8ops[64]=Device_ValidateDevice;
        dev8ops[72]=D8_DrawUP; dev8ops[76]=D8_VertexShader; dev8ops[88]=D8_Ok2;
        tex8ops[13]=D8_One; tex8ops[14]=D8_LevelDesc; tex8ops[15]=D8_Level;
        tex8ops[16]=D8_LockLevel; tex8ops[17]=D8_Ok2; tex8ops[18]=D8_Ok2;
        surf8ops[8]=D8_Desc; surf8ops[9]=D8_Lock; surf8ops[10]=D8_Ok1;
    }
    return_stdcall(cpu,com_new(&api8,&g_device),1);
}
