/* C end of the actual IWM1 transport, built with and without sanitizers. */
#include "../metal-plugin/wire.h"
#include "../metal-plugin/wire087.h"
#include "../../tests/apps/MetalTriangle/TriangleShaders.h"
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "fixture.h"

static IWClient client;
static bool presenter_test;
static IWBytes reply;
static void rpc(enum IWOpcode op, const void *data, size_t n) {
    if (!iw_rpc(&client, op, data, n, &reply)) {
        fprintf(stderr, "op %d: %s\n", op, client.error);
        abort();
    }
}
static uint32_t word(void) {
    uint32_t v;
    assert(reply.size == 4);
    memcpy(&v, reply.data, 4);
    return v;
}
static void stage(uint32_t lib, const char *name, unsigned expected) {
    IWBytes req = {0};
    assert(iw_append(&req, &lib, 4) && iw_append(&req, name, strlen(name)));
    rpc(IW_FUNCTION, req.data, req.size);
    assert(word() == expected);
    iw_free(&req);
}
static uint32_t make_pipeline(uint32_t lib, const char *v, const char *f, const IWBlend *blend) {
    stage(lib, v, 1);
    stage(lib, f, 2);
    uint32_t head[] = {80, lib, lib, (uint32_t)strlen(v)};
    IWBytes req = {0};
    if (blend) assert(iw_append(&req,blend,sizeof(*blend)));
    assert(iw_append(&req, head, sizeof(head)) && iw_append(&req,v,strlen(v)) && iw_append(&req,f,strlen(f)));
    rpc(blend ? IW_PIPELINE2 : IW_PIPELINE, req.data, req.size);
    uint32_t state = word();
    iw_free(&req);
    rpc(IW_RELEASE, &lib, 4);
    return state;
}
static uint32_t pipeline(const char *source) {
    rpc(IW_MSL,source,strlen(source));
    return make_pipeline(word(),"position","color",NULL);
}
static void render(IWImage image, IWPass p, IWBytes draws) {
    if (!iw_render(&client, image, p, &draws)) {
        fprintf(stderr, "render: %s\n", client.error);
        abort();
    }
    assert(iw_wait_queue(&client) == IWCompleted);
}
static IWBytes triangle(uint32_t pso, unsigned x, unsigned y, unsigned w, unsigned h, const float *vertices,
                        const float *tint) {
    IWDraw draw = {pso, 3, 0, 3, {x, y, w, h}, {0, 0, 64, 64, 0, 1}, 2};
    IWBinding v = {1, 0, 48}, f = {2, 0, 16};
    IWBytes b = {0};
    assert(iw_append(&b, &draw, sizeof(draw)) && iw_append(&b, &v, sizeof(v)) &&
           iw_append(&b, vertices, v.size) && iw_append(&b, &f, sizeof(f)) && iw_append(&b, tint, f.size));
    return b;
}
static void scanout_frames(IWImage image,uint32_t pso,const float *verts,const float *tint) {
    const uint32_t config[] = {64,64,80};
    rpc(IW_SCANOUT_CONFIG,config,sizeof(config));
    assert(word()==(IW_COPY_BGRA|IW_AHARDWAREBUFFER));
    const IWPass pass = {64,64,2,1,{1,0,1,1}};
    IWBytes draw = triangle(pso,32,16,24,32,verts,tint);
    uint32_t snapshot=0;
    assert(iw_scanout_pass(&client,pass,&draw,NULL,&snapshot) && snapshot);
    // Rotate both compositor allocations before reading the old drawable.
    for (unsigned i=0; i<4; ++i) {
        IWPass clear={64,64,2,1,{0,(float)(i&1),1,1}};
        assert(iw_scanout_pass(&client,clear,&(IWBytes){0},NULL,NULL));
    }
    rpc(IW_SCANOUT_READ,&snapshot,4);
    assert(reply.size==64*64*4);
    for (unsigned y=0; y<64; ++y) for (unsigned x=0; x<64; ++x) {
        bool yellow=x>=32 && x<56 && y>=16 && y<48;
        uint8_t pixel[]={yellow?0:255,yellow?255:0,255,255};
        assert(!memcmp(reply.data+(y*64+x)*4,pixel,4));
    }
    assert(iw_scanout_pass(&client,pass,&draw,&image,NULL));
    for (unsigned y=0; y<64;++y) assert(!memcmp(image.bytes+y*image.stride,reply.data+y*256,256));
    rpc(IW_RELEASE,&snapshot,4);
    assert(!iw_rpc(&client,IW_SCANOUT_READ,&snapshot,4,&reply));
    rpc(IW_SCANOUT_DRAIN,NULL,0);
    rpc(IW_PRESENT_CAPS,NULL,0); assert(word()==IW_COPY_BGRA);
    iw_free(&draw);
    puts("IWC1 sender/receiver: 6 AHB frames, release/reuse/drain, immediate + deferred BGRA 4096/4096; display rate unmeasured");
}
static size_t verify(IWImage im, unsigned x, unsigned y, unsigned w, unsigned h, const uint8_t inside[4],
                     const uint8_t outside[4]) {
    uint8_t witness[64 * 256];
    size_t covered = 0;
    assert(iw_copy_to_buffer(im, (IWOrigin){0}, (IWSize){64, 64, 1}, witness, sizeof(witness), 0, 256, 0));
    for (unsigned j = 0; j < 64; ++j) {
        for (unsigned i = 0; i < 64; ++i) {
            bool in = i >= x && i < x + w && j >= y && j < y + h;
            covered += in;
            assert(!memcmp(witness + (j * 64 + i) * 4, in ? inside : outside, 4));
        }
        assert(im.bytes[j * im.stride + 256] == 0xcd);
    }
    return covered;
}
static void binding(IWBytes *b, uint32_t kind, uint32_t index, const void *data, size_t size) {
    IWBinding h = {kind,index,(uint32_t)size};
    assert(iw_append(b,&h,sizeof(h)) && iw_append(b,data,size));
}
static void air_frame(IWImage image) {
    rpc(IW_AIR, iw_air, sizeof(iw_air));
    uint32_t p = make_pipeline(word(),"colored_vertex","colored_fragment",NULL);
    IWDraw d = {p,3,0,3,{0,0,64,64},{0,0,64,64,0,1},2};
    IWBytes draw = {0};
    assert(iw_append(&draw,&d,sizeof(d)));
    const float xy[] = {-1,-1,3,-1,-1,3}, colors[] = {0,1,0,1,0,1,0,1,0,1,0,1};
    binding(&draw,IW_VERTEX_BUFFER,0,xy,sizeof(xy));
    binding(&draw,IW_VERTEX_BUFFER,1,colors,sizeof(colors));
    render(image,(IWPass){64,64,2,1,{0,0,0,1}},draw);
    const uint8_t green[] = {0,255,0,255};
    assert(verify(image,0,0,64,64,green,green) == 4096);
    rpc(IW_RELEASE,&p,4);
    iw_free(&draw);
    puts("AIR metallib: 4096/4096 green (two vertex buffers)");
}
static void resident_air_frame(void) {
    /* fillBuffer executes on a shared guest buffer. WRITE carries only its selected
     * rows; offsets, padding and unaligned heads/tails are not Vulkan buffer IDs. */
    uint8_t shared[17];
    memset(shared, 0x7f, sizeof(shared));
    assert(iw_fill_range(shared,sizeof(shared),1,5,0xab));
    assert(iw_fill_range(shared,sizeof(shared),9,5,0xcd));
    const uint32_t mask_desc[] = {10,5,2,1,1,1,24,2};
    rpc((enum IWOpcode)IW087_IMAGE,mask_desc,sizeof(mask_desc));
    uint32_t mask = word(), region[] = {mask,0,0,0,0,5,2,10};
    IWBytes upload = {0};
    assert(iw_append(&upload,region,sizeof(region)) && iw_append(&upload,shared+1,5) && iw_append(&upload,shared+9,5));
    rpc((enum IWOpcode)IW087_WRITE,upload.data,upload.size);
    rpc((enum IWOpcode)IW087_READ,region,sizeof(region)-4);
    assert(reply.size==10 && !memcmp(reply.data,shared+1,5) && !memcmp(reply.data+5,shared+9,5));
    assert(shared[0]==0x7f && shared[6]==0x7f && shared[8]==0x7f && shared[14]==0x7f);
    rpc(IW_RELEASE,&mask,4); iw_free(&upload);
    rpc(IW_AIR, iw_air, sizeof(iw_air));
    uint32_t lib = word();
    const uint32_t fields[] = {70,0,0,1, 0,1,0,0,1,0,0,15, lib,lib,14,16};
    IWBytes pso_req = {0}, packet = {0}, draw = {0}, bindings = {0};
    assert(iw_append(&pso_req, fields, sizeof(fields)) &&
           iw_append(&pso_req, "colored_vertexcolored_fragment", 30));
    rpc((enum IWOpcode)IW087_PIPELINE, pso_req.data, pso_req.size);
    uint32_t pso = word();
    const uint32_t desc[] = {70,8,8,1,1,1,10,2};
    rpc((enum IWOpcode)IW087_IMAGE, desc, sizeof(desc));
    uint32_t image = word();
    IW087Pass pass = {.width=8, .height=8, .color={image,0,0}, .cLoad=2, .cStore=1,
                      .clear={1,0,0,1}, .clearDepth=1, .drawCount=1};
    IW087Draw d = {.pso=pso, .primitive=3, .indexKind=1, .count=3, .instances=2,
                   .firstInstance=3, .baseVertex=-1, .scissor={0,0,8,8}, .viewport={0,0,8,8,0,1},
                   .ds=iw087_default_depth_stencil()};
    const float xy[] = {-1,-1,3,-1,-1,3}, colors[] = {0,1,0,1,0,1,0,1,0,1,0,1};
    const uint16_t indices[] = {1,2,3};
    binding(&bindings,IW_VERTEX_BUFFER,0,xy,sizeof(xy));
    binding(&bindings,IW_VERTEX_BUFFER,1,colors,sizeof(colors));
    assert(iw087_append_pass_header(&packet.data,&packet.size,&packet.capacity,&pass));
    assert(iw087_append_draw(&draw.data,&draw.size,&draw.capacity,&d,indices,sizeof(indices),
                             2,bindings.data,bindings.size));
    uint32_t n = (uint32_t)draw.size;
    assert(iw_append(&packet,&n,4) && iw_append(&packet,draw.data,draw.size));
    rpc((enum IWOpcode)IW087_PASS,packet.data,packet.size);
    const uint32_t read[] = {image,0,0,0,0,8,8};
    rpc((enum IWOpcode)IW087_READ,read,sizeof(read));
    assert(reply.size==256);
    const uint8_t green[] = {0,255,0,255};
    for (size_t i=0;i<reply.size;i+=4) assert(!memcmp(reply.data+i,green,4));
    rpc(IW_RELEASE,&image,4); rpc(IW_RELEASE,&pso,4); rpc(IW_RELEASE,&lib,4);
    iw_free(&pso_req); iw_free(&bindings); iw_free(&draw); iw_free(&packet);
    puts("metal-087-v1 C packer: indexed AIR render, 64/64 green");
}
static void textured_frame(IWImage image) {
    static const char source[] = "#include <metal_stdlib>\nusing namespace metal;\n"
      "struct V { float4 pos [[position]]; float2 uv; };\n"
      "vertex V quad(uint i [[vertex_id]], constant float4 *v [[buffer(2)]], constant float2 *uv [[buffer(5)]])"
      " { V o; o.pos=v[i]; o.uv=uv[i]; return o; }\n"
      "fragment float4 sampleColor(V in [[stage_in]], texture2d<float> tex [[texture(3)]], sampler smp [[sampler(1)]],"
      " constant float4 &scale [[buffer(2)]], constant float4 &bias [[buffer(5)]])"
      " { return tex.sample(smp,in.uv)*scale+bias; }\n";
    rpc(IW_MSL,source,sizeof(source)-1);
    IWBlend blend = {1,4,5,0,1,1,2,15}; /* source-over RGB; destination alpha minus source alpha */
    uint32_t p = make_pipeline(word(),"quad","sampleColor",&blend);
    uint8_t storage[24] = {0};
    IWImage src = {storage,sizeof(storage),12,2,2};
    const uint8_t rows[] = {255,0,0,128, 0,255,0,128, 99,99,99,99, 0,0,255,128, 255,255,255,128};
    assert(iw_replace_region(src,(IWRegion){{0,0,0},{2,2,1}},rows,12));
    IWBytes req = {0};
    assert(iw_texture_packet(&req,src,70)); /* RGBA */
    assert(!iw_rpc(&client,IW_TEXTURE,req.data,req.size-1,&reply));
    rpc(IW_TEXTURE,req.data,req.size);
    uint32_t tex = word();
    iw_free(&req);
    IWSampler state = {0,0,0,0};
    rpc(IW_SAMPLER,&state,sizeof(state));
    uint32_t sampler = word();
    state.min = 7;
    assert(!iw_rpc(&client,IW_SAMPLER,&state,sizeof(state),&reply));
    const float xy[] = {-1,1,0,1, -1,-1,0,1, 1,1,0,1, 1,-1,0,1}, uv[] = {0,0, 0,1, 1,0, 1,1};
    const float scale[] = {1,1,1,1}, swap[] = {0,0,1,1}, bias[] = {0,0,0,0};
    IWPass pass = {64,64,2,1,{0,0,1,1}};
    IWBytes draws = {0};
    for (unsigned i=0;i<2;++i) {
        IWDraw d = {p,4,0,4,{i*32,0,32,64},{0,0,64,64,0,1},6};
        assert(iw_append(&draws,&d,sizeof(d)));
        binding(&draws,IW_VERTEX_BUFFER,2,xy,sizeof(xy));
        binding(&draws,IW_VERTEX_BUFFER,5,uv,sizeof(uv));
        binding(&draws,IW_FRAGMENT_BUFFER,2,i ? swap : scale,sizeof(scale));
        binding(&draws,IW_FRAGMENT_BUFFER,5,bias,sizeof(bias));
        binding(&draws,IW_FRAGMENT_TEXTURE,3,&tex,4);
        binding(&draws,IW_FRAGMENT_SAMPLER,1,&sampler,4);
    }
    if (!iw_render_pass(&client,image,pass,&draws,true)) { fprintf(stderr,"texture: %s\n",client.error); abort(); }
    assert(iw_wait_queue(&client)==IWCompleted);
    const uint8_t colors[][4] = {{127,0,128,127},{127,0,0,127},{255,0,0,127},{255,0,0,127}};
    for (size_t y=0;y<64;++y) for (size_t x=0;x<64;++x)
        assert(!memcmp(image.bytes+y*image.stride+x*4,colors[(y>=32)*2+(x>=32)],4));
    rpc(IW_AIR,iw_air,sizeof(iw_air));
    uint32_t air = make_pipeline(word(),"colored_vertex","sample_quad",&blend);
    const float air_xy[] = {-1,1,-1,-1,1,1,1,-1}, unused_colors[16] = {0};
    IWDraw quad = {air,4,0,4,{0,0,64,64},{0,0,64,64,0,1},4};
    IWBytes air_draw = {0};
    assert(iw_append(&air_draw,&quad,sizeof(quad)));
    binding(&air_draw,IW_VERTEX_BUFFER,0,air_xy,sizeof(air_xy));
    binding(&air_draw,IW_VERTEX_BUFFER,1,unused_colors,sizeof(unused_colors));
    binding(&air_draw,IW_FRAGMENT_TEXTURE,3,&tex,4);
    binding(&air_draw,IW_FRAGMENT_SAMPLER,1,&sampler,4);
    if (!iw_render_pass(&client,image,pass,&air_draw,true)) { fprintf(stderr,"AIR texture: %s\n",client.error); abort(); }
    const uint8_t air_colors[][4] = {{127,0,128,127},{127,128,0,127},{255,0,0,127},{255,128,128,127}};
    for (size_t y=0;y<64;++y) for (size_t x=0;x<64;++x)
        assert(!memcmp(image.bytes+y*image.stride+x*4,air_colors[(y>=32)*2+(x>=32)],4));
    puts("AIR textured alpha quad: 4096/4096 BGRA, four sampled quadrants");
    iw_free(&air_draw);
    rpc(IW_RELEASE,&air,4);
    rpc(IW_RELEASE,&tex,4);
    assert(!iw_render_pass(&client,image,pass,&draws,true)); /* stale image cannot draw */
    assert(iw_wait_queue(&client)==IWCompleted);
    rpc(IW_RELEASE,&sampler,4);
    rpc(IW_RELEASE,&p,4);
    iw_free(&draws);
    puts("textured alpha quad: 4096/4096 BGRA; two draws, 2 vertex + 2 fragment buffers; stale texture rejected");
}
int main(int argc, char **argv) {
    assert(argc == 2 || argc == 3);
    presenter_test=getenv("IOSWINE_METAL_TEST_SCANOUT") && !strcmp(getenv("IOSWINE_METAL_TEST_SCANOUT"),"1");
#ifdef __ANDROID__
    if (!getenv("IOSWINE_METAL_CACHE_DIR")) assert(setenv("IOSWINE_METAL_CACHE_DIR","./metal-cache",1) == 0);
#endif
    char dir[] = "./iwm-selftest.XXXXXX", private_socket[sizeof(dir)+8];
    const char *path = argv[2];
    if (!path) {
        assert(mkdtemp(dir));
        snprintf(private_socket,sizeof(private_socket),"%s/socket",dir);
        path = private_socket;
    }
    assert(access(path,F_OK) != 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() == 1)
            _exit(126);
        execl(argv[1], argv[1], path, (char *)NULL);
        _exit(127);
    }
    for (unsigned i = 0; !iw_connect(&client, path); ++i) {
        assert(i < 500);
        struct timespec delay = {0, 10000000};
        nanosleep(&delay, NULL);
    }
    rpc(IW_HELLO, NULL, 0);
    assert(reply.size);
    printf("Vulkan: %s\n", reply.data);
    if (iw087_hello_has_token((char *)reply.data,reply.size,IW087_TOKEN)) resident_air_frame();
    rpc(IW_PRESENT_CAPS,NULL,0);
    assert(word() == IW_COPY_BGRA);
    const uint32_t bad_config[] = {0,64,80}, config[] = {64,64,80};
    assert(!iw_rpc(&client,IW_SCANOUT_CONFIG,bad_config,sizeof(bad_config),&reply));
    if (!presenter_test) {
        rpc(IW_SCANOUT_CONFIG,config,sizeof(config));
        assert(word()==IW_COPY_BGRA);
    }
    rpc(IW_SCANOUT_DRAIN,NULL,0);
    assert(reply.size==0);
    if (!presenter_test) puts("scanout: invalid offer rejected; no presenter -> copy only; drain OK");
    uint8_t storage[64 * 272];
    memset(storage, 0xcd, sizeof(storage));
    IWImage im = {storage, sizeof(storage), 272, 64, 64};
    const uint8_t cyan[] = {255, 255, 0, 255}, magenta[] = {255, 0, 255, 255}, yellow[] = {0, 255, 255, 255};
    IWPass pass = {64, 64, 2, 1, {0, 1, 1, 1}};
    render(im, pass, (IWBytes){0});
    verify(im, 0, 0, 64, 64, cyan, cyan);
    puts("frame=1 status=4 4096/4096 BGRA cyan");
    uint32_t pso = pipeline(TRIANGLE_SOURCE("1.0"));
    const float verts[] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1}, tint[] = {1, 1, 0, 1};
    IWBytes draw = triangle(pso, 32, 16, 24, 32, verts, tint);
    pass.clear[0] = 1;
    pass.clear[1] = 0;
    render(im, pass, draw);
    assert(verify(im, 32, 16, 24, 32, yellow, magenta) == 768);
    iw_free(&draw);
    puts("frame=2 status=4 4096/4096 BGRA: 768 yellow, 3328 magenta");
    if (presenter_test) scanout_frames(im,pso,verts,tint);
    uint32_t half = pipeline(TRIANGLE_SOURCE("0.5"));
    const float green[] = {0, 1, 0, 1};
    const uint8_t scaled[] = {0, 128, 0, 128};
    draw = triangle(half, 1, 5, 11, 7, verts, green);
    render(im, pass, draw);
    iw_free(&draw);
    assert(verify(im, 1, 5, 11, 7, scaled, magenta) == 77);
    pass.load = 1;
    render(im, pass, (IWBytes){0});
    assert(verify(im, 1, 5, 11, 7, scaled, magenta) == 77);
    pass.store = 0;
    render(im, pass, (IWBytes){0});
    assert(verify(im, 1, 5, 11, 7, scaled, magenta) == 77);
    puts("variant: fragment * 0.5, moved scissor, 77 pixels; load/store and discard OK");
    const float upper[] = {-1, 0, 0, 1, 3, 0, 0, 1, -1, 4, 0, 1};
    draw = triangle(pso, 0, 0, 64, 64, upper, tint);
    IWDraw header;
    memcpy(&header, draw.data, sizeof(header));
    const float viewport[] = {12, 20, 24, 16, 0, 1};
    memcpy(header.viewport, viewport, sizeof(viewport));
    memcpy(draw.data, &header, sizeof(header));
    pass.load = 2;
    pass.store = 1;
    render(im, pass, draw);
    assert(verify(im, 12, 20, 24, 8, yellow, magenta) == 192);
    iw_free(&draw);
    puts("variant: new vertices + viewport select top 192 pixels");
    textured_frame(im);
    air_frame(im);
    assert(!iw_rpc(&client, IW_MSL, "vertex float4 !", 15, &reply));
    printf("invalid source rejected: %s\n", client.error);
    assert(!iw_rpc(&client, IW_AIR, "MTLB", 4, &reply));
    assert(iw_wait_queue(&client) == IWCompleted);
    assert(!kill(child, SIGTERM));
    int st;
    assert(waitpid(child, &st, 0) == child && WIFSIGNALED(st));
    assert(iw_wait_queue(&client) == IWError);
    puts("helper disconnected: status=5");
    iw_free(&reply);
    iw_close(&client);
    assert(!unlink(path));
    if (argc == 2) assert(!rmdir(dir));
    return 0;
}
