#include "host.h"
#include <d3d8.h>
#ifdef _WIN32
#include "win_gl.h"
#else
/* Native OpenGL entry points are cdecl, not the SDK's Win32 stdcall. */
#undef APIENTRY
#undef APIENTRYP
#define GL_GLEXT_PROTOTYPES 1
#include <SDL_opengl.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <limits.h>

/* Retail renderer: 4ee680 creates FVF 1c2/2c2/1c4 streams and INDEX16
 * buffers; 4f17af draws indexed triangles; 4f41f8 draws lines. Texture
 * upload at 4f50ab/4f50bf/4f511c uses system-memory mipmaps followed by
 * UpdateTexture. Render/texture state translation lives at 4ef7c0-4f03d7.
 * No Windows driver, DLL, or executable is loaded by this module. */
#define STAGES 2
#define LEVELS 16
#define STATES 256
#define TSTATES 33

typedef struct Object Object;
typedef struct Device Device;
typedef struct Texture Texture;
typedef struct Surface Surface;
typedef struct Buffer Buffer;
enum { O_D3D, O_DEVICE, O_TEXTURE, O_SURFACE, O_VERTEX, O_INDEX };
struct Object {
    const void *vt;
    ULONG refs;
    unsigned kind;
    Device *device;
    Object *next;
};
typedef struct {
    Object o;
} D3D;
typedef struct {
    UINT width, height, pitch, size;
    BYTE *data;
    bool locked, readonly, dirty, uploaded;
} Level;
struct Texture {
    Object o;
    D3DFORMAT format;
    D3DPOOL pool;
    DWORD usage, priority, lod;
    UINT levels;
    GLuint name;
    Level level[LEVELS];
};
struct Surface {
    Object o;
    Texture *texture;
    UINT level;
    D3DSURFACE_DESC desc;
    Level image;
    bool backbuffer, depth;
};
struct Buffer {
    Object o;
    BYTE *data;
    UINT size;
    DWORD usage, fvf, priority;
    D3DPOOL pool;
    D3DFORMAT format;
    bool locked;
};
struct Device {
    Object o;
    D3D *parent;
    SDL_GLContext context;
    GLuint framebuffer, color_buffer, depth_buffer;
    D3DPRESENT_PARAMETERS pp;
    D3DDEVICE_CREATION_PARAMETERS creation;
    D3DCAPS8 caps;
    D3DVIEWPORT8 viewport;
    D3DMATRIX world, view, projection, texture_matrix[STAGES];
    DWORD rs[STATES], ts[STAGES][TSTATES];
    Texture *textures[STAGES];
    Buffer *stream, *indices;
    UINT stride, base_vertex;
    DWORD fvf, bound_fvf;
    BYTE components[3 + STAGES], offsets[3 + STAGES], vertex_size;
    Surface *backbuffer, *depth;
    GLuint program;
    GLint u_world, u_view, u_projection, u_viewport, u_transformed;
    GLint u_texture_matrix[STAGES], u_coord[STAGES], u_project[STAGES];
    GLint u_enabled[STAGES], u_colorop[STAGES], u_alphaop[STAGES];
    GLint u_carg[STAGES][3], u_aarg[STAGES][3];
    GLint u_factor, u_specular, u_fog, u_fogmode, u_fogstart, u_fogend;
    GLint u_fogdensity, u_fogcolor, u_pointsize, u_zbias;
    bool scene, state_dirty, world_dirty;
};
static Object *objects;
static Device *active;
static IDirect3D8Vtbl d3d_vt;
static IDirect3DDevice8Vtbl device_vt;
static IDirect3DTexture8Vtbl texture_vt;
static IDirect3DSurface8Vtbl surface_vt;
static IDirect3DVertexBuffer8Vtbl vertex_vt;
static IDirect3DIndexBuffer8Vtbl index_vt;
static bool vtables_ready;
static ULONG WINAPI object_addref(void *self);
static ULONG WINAPI object_release(void *self);
static HRESULT unsupported(const char *what)
{
    host_log("video: unsupported %s\n", what);
    return D3DERR_NOTAVAILABLE;
}
static void WINAPI missing_method(void) { host_fail("unsupported Direct3D8 COM method"); }
static void init_table(void *table, size_t size)
{
    void (*fn)(void) = (void (*)(void))missing_method;
    for (size_t i = 0; i < size; i += sizeof(fn))
        memcpy((BYTE *)table + i, &fn, sizeof(fn));
}
static void *new_object(size_t size, unsigned kind, Device *device, const void *vt)
{
    Object *o = calloc(1, size);
    if (!o)
        return NULL;
    o->vt = vt;
    o->refs = 1;
    o->kind = kind;
    o->device = device;
    o->next = objects;
    objects = o;
    return o;
}
static bool guid_is(REFIID a, DWORD x, WORD y, WORD z, const BYTE tail[8])
{
    return a && a->Data1 == x && a->Data2 == y && a->Data3 == z && !memcmp(a->Data4, tail, 8);
}
static HRESULT WINAPI object_query(void *self, REFIID iid, void **out)
{
    static const BYTE unknown[8] = {0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    static const BYTE d3d[8] = {0xb0, 0xcf, 0x98, 0xfe, 0xfd, 0xff, 0x95, 0x12};
    static const BYTE dev[8] = {0x86, 0xb6, 0xd7, 0xb4, 0x85, 0x47, 0xb6, 0xcf};
    static const BYTE tex[8] = {0xb1, 0x2e, 0x7e, 0xec, 0xe1, 0xec, 0x93, 0x58};
    static const BYTE basetex[8] = {0xab, 0x78, 0xdb, 0x99, 0xb2, 0xbb, 0x67, 0x8e};
    static const BYTE resource[8] = {0xb4, 0x45, 0x7d, 0x14, 0x30, 0xd7, 0xb3, 0x3f};
    static const BYTE surf[8] = {0x88, 0x2f, 0x2f, 0xf5, 0xba, 0xe0, 0x21, 0xdd};
    static const BYTE vb[8] = {0xb3, 0xdd, 0x7d, 0x14, 0x30, 0xd7, 0xb3, 0x3f};
    static const BYTE ib[8] = {0x9d, 0x92, 0xdb, 0x0e, 0x3d, 0x75, 0x0f, 0x86};
    Object *o = self;
    if (!out)
        return E_POINTER;
    *out = NULL;
    bool ok = guid_is(iid, 0, 0, 0, unknown);
    if (o->kind == O_D3D)
        ok |= guid_is(iid, 0x1dd9e8da, 0x1c77, 0x4d40, d3d);
    if (o->kind == O_DEVICE)
        ok |= guid_is(iid, 0x7385e5df, 0x8fe8, 0x41d5, dev);
    if (o->kind == O_TEXTURE)
        ok |= guid_is(iid, 0xe4cdd575, 0x2866, 0x4f01, tex) || guid_is(iid, 0xb4211cfa, 0x51b9, 0x4a9f, basetex);
    if (o->kind == O_SURFACE)
        ok |= guid_is(iid, 0xb96eebca, 0xb326, 0x4ea5, surf);
    if (o->kind == O_VERTEX)
        ok |= guid_is(iid, 0x8aeeefac, 0x05f9, 0x44d4, vb);
    if (o->kind == O_INDEX)
        ok |= guid_is(iid, 0x0e689c9a, 0x053d, 0x44a0, ib);
    if (o->kind == O_TEXTURE || o->kind == O_VERTEX || o->kind == O_INDEX)
        ok |= guid_is(iid, 0x1b36bb7b, 0x09b7, 0x410a, resource);
    if (!ok)
        return E_NOINTERFACE;
    object_addref(self);
    *out = self;
    return S_OK;
}
static ULONG WINAPI object_addref(void *self) { return ++((Object *)self)->refs; }
static bool make_current(Device *d)
{
    if (!d || !d->context || !host_window)
        return false;
    if (SDL_GL_GetCurrentContext() != d->context && SDL_GL_MakeCurrent(host_window, d->context))
        return false;
    return true;
}
static void replace_object(void **slot, void *value)
{
    if (*slot == value)
        return;
    if (value)
        object_addref(value);
    void *old = *slot;
    *slot = value;
    if (old)
        object_release(old);
}
static ULONG WINAPI object_release(void *self)
{
    Object *o = self;
    if (--o->refs)
        return o->refs;
    Object **link = &objects;
    while (*link != o)
        link = &(*link)->next;
    *link = o->next;
    if (o->kind == O_TEXTURE) {
        Texture *t = self;
        if (t->name && make_current(o->device))
            glDeleteTextures(1, &t->name);
        for (UINT i = 0; i < t->levels; ++i)
            free(t->level[i].data);
    } else if (o->kind == O_VERTEX || o->kind == O_INDEX)
        free(((Buffer *)self)->data);
    else if (o->kind == O_SURFACE) {
        Surface *s = self;
        if (s->texture)
            object_release(s->texture);
        free(s->image.data);
    } else if (o->kind == O_DEVICE) {
        Device *d = self;
        for (UINT i = 0; i < STAGES; ++i)
            replace_object((void **)&d->textures[i], NULL);
        replace_object((void **)&d->stream, NULL);
        replace_object((void **)&d->indices, NULL);
        if (d->backbuffer)
            object_release(d->backbuffer);
        if (d->depth)
            object_release(d->depth);
        if (make_current(d) && d->program)
            glDeleteProgram(d->program);
        for (Object *p = objects; p; p = p->next)
            if (p->device == d) {
                if (p->kind == O_TEXTURE && ((Texture *)p)->name && make_current(d)) {
                    glDeleteTextures(1, &((Texture *)p)->name);
                    ((Texture *)p)->name = 0;
                }
                p->device = NULL;
            }
        if (d->context)
            SDL_GL_DeleteContext(d->context);
        if (active == d)
            active = NULL;
        object_release(d->parent);
    }
    free(o);
    return 0;
}
static HRESULT gl_result(const char *where)
{
    GLenum e = glGetError();
    if (!e)
        return D3D_OK;
    host_log("video: OpenGL error 0x%x in %s\n", e, where);
    while (glGetError()) {
    }
    return e == GL_OUT_OF_MEMORY ? D3DERR_OUTOFVIDEOMEMORY : D3DERR_DRIVERINTERNALERROR;
}
static void identity(D3DMATRIX *m)
{
    memset(m, 0, sizeof(*m));
    for (int i = 0; i < 4; ++i)
        m->m[i][i] = 1;
}
/* Allocation, CPU locks and GL uploads must agree on the pixel layout. */
static const struct PixelFormat {
    unsigned short bytes, internal, external, type;
} formats[] = {
    [D3DFMT_R8G8B8]   = {3, GL_RGB8, GL_BGR, GL_UNSIGNED_BYTE},
    [D3DFMT_A8R8G8B8] = {4, GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE},
    [D3DFMT_X8R8G8B8] = {4, GL_RGB8, GL_BGRA, GL_UNSIGNED_BYTE},
    [D3DFMT_R5G6B5]   = {2, GL_RGB8, GL_RGB, GL_UNSIGNED_SHORT_5_6_5},
    [D3DFMT_X1R5G5B5] = {2, GL_RGB8, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV},
    [D3DFMT_A1R5G5B5] = {2, GL_RGBA8, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV},
    [D3DFMT_A4R4G4B4] = {2, GL_RGBA8, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV},
    [D3DFMT_A8]       = {1, GL_ALPHA8, GL_ALPHA, GL_UNSIGNED_BYTE},
    [D3DFMT_L8]       = {1, GL_LUMINANCE8, GL_LUMINANCE, GL_UNSIGNED_BYTE},
    [D3DFMT_A8L8]     = {2, GL_LUMINANCE8_ALPHA8, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE},
};
static int bytes_per_pixel(D3DFORMAT f)
{
    return (unsigned)f < SDL_arraysize(formats) ? formats[f].bytes : 0;
}
static bool color_format(D3DFORMAT f) { return bytes_per_pixel(f) != 0; }
static bool display_format(D3DFORMAT f)
{
    return f == D3DFMT_R5G6B5 || f == D3DFMT_X1R5G5B5 || f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8;
}
static bool depth_format(D3DFORMAT f) { return f == D3DFMT_D16 || f == D3DFMT_D24X8 || f == D3DFMT_D24S8; }
static bool level_alloc(Level *l, UINT w, UINT h, D3DFORMAT format)
{
    int bpp = bytes_per_pixel(format);
    if (!bpp || !w || !h || w > 32768 || h > 32768)
        return false;
    uint64_t pitch = ((uint64_t)w * bpp + 3) & ~3ull, size = pitch * h;
    if (size > UINT_MAX)
        return false;
    l->data = calloc(1, (size_t)size);
    if (!l->data)
        return false;
    l->width = w;
    l->height = h;
    l->pitch = pitch;
    l->size = size;
    l->dirty = true;
    return true;
}
static void level_desc(Texture *t, UINT i, D3DSURFACE_DESC *out)
{
    Level *l = &t->level[i];
    *out = (D3DSURFACE_DESC){.Format = t->format,
                             .Type = D3DRTYPE_SURFACE,
                             .Usage = t->usage,
                             .Pool = t->pool,
                             .Size = l->size,
                             .MultiSampleType = D3DMULTISAMPLE_NONE,
                             .Width = l->width,
                             .Height = l->height};
}
static HRESULT level_lock(Level *l, D3DFORMAT f, D3DLOCKED_RECT *out, const RECT *r, DWORD flags)
{
    if (!out || l->locked || !l->data)
        return D3DERR_INVALIDCALL;
    RECT full = {0, 0, l->width, l->height};
    if (!r)
        r = &full;
    if (r->left < 0 || r->top < 0 || r->right <= r->left || r->bottom <= r->top || (UINT)r->right > l->width ||
        (UINT)r->bottom > l->height)
        return D3DERR_INVALIDCALL;
    out->Pitch = l->pitch;
    out->pBits = l->data + r->top * l->pitch + r->left * bytes_per_pixel(f);
    l->locked = true;
    l->readonly = (flags & D3DLOCK_READONLY) != 0;
    return D3D_OK;
}
static HRESULT level_unlock(Level *l)
{
    if (!l->locked)
        return D3DERR_INVALIDCALL;
    l->locked = false;
    if (!l->readonly)
        l->dirty = true;
    return D3D_OK;
}
/* Caller owns the current device context; all levels use four-byte row alignment. */
static bool upload_texture(Texture *t)
{
    bool fresh = !t->name;
    if (fresh)
        glGenTextures(1, &t->name);
    glBindTexture(GL_TEXTURE_2D, t->name);
    if (fresh)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, t->levels - 1);
    const struct PixelFormat *f = &formats[t->format];
    for (UINT i = 0; i < t->levels; ++i) {
        Level *l = &t->level[i];
        if (l->locked)
            return false;
        if (!l->dirty)
            continue;
        if (!l->uploaded)
            glTexImage2D(GL_TEXTURE_2D, i, f->internal, l->width, l->height, 0, f->external, f->type, l->data);
        else
            glTexSubImage2D(GL_TEXTURE_2D, i, 0, 0, l->width, l->height, f->external, f->type, l->data);
        l->uploaded = true;
        l->dirty = false;
    }
    return true;
}

/* A fixed-function D3D8 pipeline, expressed in GL 2.1 shaders so that packed
 * ARGB vertex arrays, RHW, independent alpha combiners and specular fog need
 * neither per-draw conversion buffers nor legacy driver-specific extensions. */
static const char vertex_source[] =
    "#version 120\n"
    "attribute vec4 position,diffuse,specular,uv0,uv1;\n"
    "uniform mat4 world,view,projection,tm0,tm1; uniform vec4 viewport;\n"
    "uniform int transformed,coord0,coord1,fogmode; uniform float fogstart,fogend,fogdensity,pointsize,zbias;\n"
    "varying vec4 vdiff,vspec,tc0,tc1; varying float vfog;\n"
    "void main(){ vec4 eye=view*world*vec4(position.xyz,1.0);\n"
    "if(transformed!=0){ float w=position.w!=0.0?1.0/position.w:1.0;\n"
    "gl_Position=vec4((position.x-viewport.x+0.5)*2.0/viewport.z-1.0,1.0-(position.y-viewport.y+0.5)*2.0/"
    "viewport.w,position.z*2.0-1.0,1.0)*w; }\n"
    "else { gl_Position=projection*eye; gl_Position.z=2.0*gl_Position.z-gl_Position.w;\n"
    "gl_Position.xy+=vec2(1.0/viewport.z,-1.0/viewport.w)*gl_Position.w; }\n"
    "gl_Position.z-=zbias*gl_Position.w; gl_PointSize=pointsize;\n"
    "vdiff=diffuse.bgra; vspec=specular.bgra; tc0=tm0*(coord0==0?uv0:uv1); tc1=tm1*(coord1==0?uv0:uv1);\n"
    "float z=abs(eye.z); vfog=vspec.a; if(transformed==0){\n"
    "if(fogmode==3) vfog=(fogend-z)/max(fogend-fogstart,0.000001);\n"
    "if(fogmode==1) vfog=exp(-fogdensity*z); if(fogmode==2) vfog=exp(-pow(fogdensity*z,2.0)); } }\n";
static const char fragment_source[] =
    "#version 120\n"
    "uniform sampler2D sampler0,sampler1; uniform vec4 factor,fogcolor; uniform int specenable,fogenable;\n"
    "uniform int enabled0,enabled1,cop0,cop1,aop0,aop1,project0,project1;\n"
    "uniform int ca00,ca01,ca02,aa00,aa01,aa02,ca10,ca11,ca12,aa10,aa11,aa12;\n"
    "varying vec4 vdiff,vspec,tc0,tc1; varying float vfog;\n"
    "vec4 arg(int n,vec4 cur,vec4 tex){ int k=n-n/16*16; vec4 v=cur;\n"
    "if(k==0)v=vdiff; if(k==2)v=tex; if(k==3)v=factor; if(k==4)v=vspec;\n"
    "if(n/32-n/64*2!=0)v=vec4(v.a); if(n/16-n/32*2!=0)v=vec4(1.0)-v; return v; }\n"
    "vec4 op(int n,vec4 x,vec4 y,vec4 a,vec4 cur,vec4 tex){\n"
    "if(n==2)return x; if(n==3)return y; if(n==4)return x*y; if(n==5)return x*y*2.0; if(n==6)return x*y*4.0;\n"
    "if(n==7)return x+y; if(n==8)return x+y-0.5; if(n==9)return (x+y-0.5)*2.0; if(n==10)return x-y;\n"
    "if(n==11)return x+y*(1.0-x); if(n==12)return mix(y,x,vdiff.a); if(n==13)return mix(y,x,tex.a);\n"
    "if(n==14)return mix(y,x,factor.a); if(n==15)return x+y*(1.0-tex.a); if(n==16)return mix(y,x,cur.a);\n"
    "if(n==18)return x+x.a*y; if(n==19)return x*y+x.a; if(n==20)return x+(1.0-x.a)*y;\n"
    "if(n==21)return (1.0-x)*y+x.a; if(n==24)return vec4(dot(x.rgb*2.0-1.0,y.rgb*2.0-1.0));\n"
    "if(n==25)return x*y+a; if(n==26)return x*a+y*(1.0-a); return cur; }\n"
    "void main(){vec4 c=vdiff;\n"
    "if(cop0!=1){vec2 uv=tc0.xy; if(project0==3)uv/=tc0.z; if(project0==4)uv/=tc0.w;\n"
    "vec4 t=enabled0!=0?texture2D(sampler0,uv):vec4(1.0);\n"
    "vec4 r=op(cop0,arg(ca01,c,t),arg(ca02,c,t),arg(ca00,c,t),c,t);\n"
    "float a=aop0==1?c.a:op(aop0,arg(aa01,c,t),arg(aa02,c,t),arg(aa00,c,t),c,t).a; c=clamp(vec4(r.rgb,a),0.0,1.0);\n"
    "if(cop1!=1){uv=tc1.xy; if(project1==3)uv/=tc1.z; if(project1==4)uv/=tc1.w;\n"
    "t=enabled1!=0?texture2D(sampler1,uv):vec4(1.0);\n"
    "r=op(cop1,arg(ca11,c,t),arg(ca12,c,t),arg(ca10,c,t),c,t);\n"
    "a=aop1==1?c.a:op(aop1,arg(aa11,c,t),arg(aa12,c,t),arg(aa10,c,t),c,t).a; c=clamp(vec4(r.rgb,a),0.0,1.0);}}\n"
    "if(specenable!=0)c.rgb=clamp(c.rgb+vspec.rgb,0.0,1.0);\n"
    "if(fogenable!=0)c.rgb=mix(fogcolor.rgb,c.rgb,clamp(vfog,0.0,1.0)); gl_FragColor=c; }\n";
static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint s = glCreateShader(type);
    if (!s)
        return 0;
    glShaderSource(s, 1, &source, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        host_log("video: shader compile failed: %s\n", host_detail(log));
        glDeleteShader(s);
        return 0;
    }
    return s;
}
static bool create_program(Device *d)
{
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_source),
           fs = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        return false;
    }
    d->program = glCreateProgram();
    glAttachShader(d->program, vs);
    glAttachShader(d->program, fs);
    const char *attrs[] = {"position", "diffuse", "specular", "uv0", "uv1"};
    for (UINT i = 0; i < 5; ++i)
        glBindAttribLocation(d->program, i, attrs[i]);
    glLinkProgram(d->program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok;
    glGetProgramiv(d->program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(d->program, sizeof(log), NULL, log);
        host_log("video: shader link failed: %s\n", host_detail(log));
        return false;
    }
#define UNIFORM(field, name) d->field = glGetUniformLocation(d->program, name)
    UNIFORM(u_world, "world");
    UNIFORM(u_view, "view");
    UNIFORM(u_projection, "projection");
    UNIFORM(u_viewport, "viewport");
    UNIFORM(u_transformed, "transformed");
    UNIFORM(u_factor, "factor");
    UNIFORM(u_specular, "specenable");
    UNIFORM(u_fog, "fogenable");
    UNIFORM(u_fogmode, "fogmode");
    UNIFORM(u_fogstart, "fogstart");
    UNIFORM(u_fogend, "fogend");
    UNIFORM(u_fogdensity, "fogdensity");
    UNIFORM(u_fogcolor, "fogcolor");
    UNIFORM(u_pointsize, "pointsize");
    UNIFORM(u_zbias, "zbias");
#undef UNIFORM
    glUseProgram(d->program);
    for (UINT i = 0; i < STAGES; ++i) {
        char name[32];
#define ULOC(field, fmt)                                                                                               \
    snprintf(name, sizeof(name), fmt, i);                                                                              \
    d->field[i] = glGetUniformLocation(d->program, name)
        ULOC(u_texture_matrix, "tm%u");
        ULOC(u_coord, "coord%u");
        ULOC(u_project, "project%u");
        ULOC(u_enabled, "enabled%u");
        ULOC(u_colorop, "cop%u");
        ULOC(u_alphaop, "aop%u");
#undef ULOC
        snprintf(name, sizeof(name), "sampler%u", i);
        glUniform1i(glGetUniformLocation(d->program, name), i);
        for (UINT j = 0; j < 3; ++j) {
            snprintf(name, sizeof(name), "ca%u%u", i, j);
            d->u_carg[i][j] = glGetUniformLocation(d->program, name);
            snprintf(name, sizeof(name), "aa%u%u", i, j);
            d->u_aarg[i][j] = glGetUniformLocation(d->program, name);
        }
    }
    return gl_result("create pipeline") == D3D_OK;
}
static void color_uniform(GLint loc, DWORD argb)
{
    glUniform4f(loc, ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f, (argb & 255) / 255.f,
                (argb >> 24) / 255.f);
}
static float float_state(DWORD v)
{
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}
static DWORD state_float(float f)
{
    DWORD v;
    memcpy(&v, &f, sizeof(v));
    return v;
}
static GLenum compare_func(DWORD c) { return c >= 1 && c <= 8 ? GL_NEVER + c - 1 : GL_ALWAYS; }
static GLenum blend_func(DWORD b)
{
    static const GLenum values[] = {GL_ZERO,
                                    GL_ZERO,
                                    GL_ONE,
                                    GL_SRC_COLOR,
                                    GL_ONE_MINUS_SRC_COLOR,
                                    GL_SRC_ALPHA,
                                    GL_ONE_MINUS_SRC_ALPHA,
                                    GL_DST_ALPHA,
                                    GL_ONE_MINUS_DST_ALPHA,
                                    GL_DST_COLOR,
                                    GL_ONE_MINUS_DST_COLOR,
                                    GL_SRC_ALPHA_SATURATE};
    return b < sizeof(values) / sizeof(values[0]) ? values[b] : GL_ONE;
}
static GLenum stencil_op(DWORD s)
{
    static const GLenum values[] = {GL_KEEP, GL_KEEP,   GL_ZERO,      GL_REPLACE,  GL_INCR,
                                    GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return s < sizeof(values) / sizeof(values[0]) ? values[s] : GL_KEEP;
}
static void toggle(GLenum cap, bool on)
{
    if (on)
        glEnable(cap);
    else
        glDisable(cap);
}
static GLenum address_mode(DWORD v)
{
    switch (v) {
    case D3DTADDRESS_MIRROR:
        return GL_MIRRORED_REPEAT;
    case D3DTADDRESS_CLAMP:
        return GL_CLAMP_TO_EDGE;
    case D3DTADDRESS_BORDER:
        return GL_CLAMP_TO_BORDER;
    default:
        return GL_REPEAT;
    }
}
static void target_size(Device *d, int *width, int *height)
{
    if (d->framebuffer) {
        *width = d->pp.BackBufferWidth;
        *height = d->pp.BackBufferHeight;
    } else SDL_GL_GetDrawableSize(host_window, width, height);
}

enum { SPLASH_WIDTH = 640, SPLASH_HEIGHT = 480 };
bool host_splash;

/* 0x4f49a0 sizes the TGA staging surface from the backbuffer descriptor.
 * Report the original canvas only while the loader converts the artwork.
 * The following progress quad shares that canvas until Present. */
void host_draw_splash(void)
{
    void (*draw)(void) = (void *)0x4fd220;
    D3DSURFACE_DESC *desc = &active->backbuffer->desc;
    D3DSURFACE_DESC saved = *desc;
    desc->Width = SPLASH_WIDTH;
    desc->Height = SPLASH_HEIGHT;
    desc->Size = SPLASH_WIDTH * SPLASH_HEIGHT * bytes_per_pixel(desc->Format);
    host_splash = true;
    active->state_dirty = true;
    draw();
    *desc = saved;
}

static int panel_offset;

int host_get_panel_offset(void)
{
    return panel_offset;
}

void host_panel_offset(int pixels)
{
    if (panel_offset == pixels) return;
    panel_offset = pixels;
    active->state_dirty = true;
}

static void apply_viewport(Device *d)
{
    int w, h;
    target_size(d, &w, &h);
    D3DVIEWPORT8 *v = &d->viewport;
    if (host_splash)
        glViewport((w - SPLASH_WIDTH) / 2, (h - SPLASH_HEIGHT) / 2, SPLASH_WIDTH, SPLASH_HEIGHT);
    else
        glViewport(((int64_t)v->X + panel_offset) * w / d->pp.BackBufferWidth,
                   h - (uint64_t)(v->Y + v->Height) * h / d->pp.BackBufferHeight,
                   (uint64_t)v->Width * w / d->pp.BackBufferWidth, (uint64_t)v->Height * h / d->pp.BackBufferHeight);
    glDepthRange(v->MinZ, v->MaxZ);
}
static HRESULT apply_state(Device *d)
{
    if (!make_current(d))
        return D3DERR_DEVICELOST;
    if (d->rs[D3DRS_LIGHTING])
        return unsupported("fixed-function lighting (retail uses prelit vertices)");
    /* Moving an object alone does not invalidate the rest of the pipeline. */
    if (d->world_dirty || d->state_dirty) {
        glUniformMatrix4fv(d->u_world, 1, GL_FALSE, &d->world.m[0][0]);
        d->world_dirty = false;
    }
    if (!d->state_dirty)
        return D3D_OK;
    DWORD *r = d->rs;
    apply_viewport(d);
    toggle(GL_DEPTH_TEST, r[D3DRS_ZENABLE] != D3DZB_FALSE);
    glDepthMask(r[D3DRS_ZWRITEENABLE] != 0);
    glDepthFunc(compare_func(r[D3DRS_ZFUNC]));
    toggle(GL_ALPHA_TEST, r[D3DRS_ALPHATESTENABLE] != 0);
    glAlphaFunc(compare_func(r[D3DRS_ALPHAFUNC]), (r[D3DRS_ALPHAREF] & 255) / 255.f);
    toggle(GL_BLEND, r[D3DRS_ALPHABLENDENABLE] != 0);
    DWORD src = r[D3DRS_SRCBLEND], dst = r[D3DRS_DESTBLEND];
    if (src == D3DBLEND_BOTHSRCALPHA) {
        src = D3DBLEND_SRCALPHA;
        dst = D3DBLEND_INVSRCALPHA;
    }
    if (src == D3DBLEND_BOTHINVSRCALPHA) {
        src = D3DBLEND_INVSRCALPHA;
        dst = D3DBLEND_SRCALPHA;
    }
    glBlendFunc(blend_func(src), blend_func(dst));
    static const GLenum equations[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT,
                                       GL_MIN,      GL_MAX};
    glBlendEquation(equations[r[D3DRS_BLENDOP]]);
    toggle(GL_CULL_FACE, r[D3DRS_CULLMODE] != D3DCULL_NONE);
    /* D3D specifies the winding to discard, GL the winding to keep. */
    glFrontFace(r[D3DRS_CULLMODE] == D3DCULL_CW ? GL_CCW : GL_CW);
    glCullFace(GL_BACK);
    glPolygonMode(GL_FRONT_AND_BACK, r[D3DRS_FILLMODE] == D3DFILL_WIREFRAME ? GL_LINE
                                     : r[D3DRS_FILLMODE] == D3DFILL_POINT   ? GL_POINT
                                                                            : GL_FILL);
    toggle(GL_DITHER, r[D3DRS_DITHERENABLE] != 0);
    toggle(GL_STENCIL_TEST, r[D3DRS_STENCILENABLE] != 0);
    glStencilFunc(compare_func(r[D3DRS_STENCILFUNC]), r[D3DRS_STENCILREF], r[D3DRS_STENCILMASK]);
    glStencilMask(r[D3DRS_STENCILWRITEMASK]);
    glStencilOp(stencil_op(r[D3DRS_STENCILFAIL]), stencil_op(r[D3DRS_STENCILZFAIL]), stencil_op(r[D3DRS_STENCILPASS]));
    DWORD mask = r[D3DRS_COLORWRITEENABLE];
    glColorMask(mask & 1, mask & 2, mask & 4, mask & 8);
    toggle(GL_LINE_SMOOTH, r[D3DRS_EDGEANTIALIAS] != 0);
    glUniformMatrix4fv(d->u_view, 1, GL_FALSE, &d->view.m[0][0]);
    glUniformMatrix4fv(d->u_projection, 1, GL_FALSE, &d->projection.m[0][0]);
    glUniform4f(d->u_viewport, d->viewport.X, d->viewport.Y, d->viewport.Width, d->viewport.Height);
    glUniform1i(d->u_transformed, (d->fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW);
    color_uniform(d->u_factor, r[D3DRS_TEXTUREFACTOR]);
    glUniform1i(d->u_specular, r[D3DRS_SPECULARENABLE] != 0);
    glUniform1i(d->u_fog, r[D3DRS_FOGENABLE] != 0);
    glUniform1i(d->u_fogmode, r[D3DRS_FOGTABLEMODE] ? r[D3DRS_FOGTABLEMODE] : r[D3DRS_FOGVERTEXMODE]);
    glUniform1f(d->u_fogstart, float_state(r[D3DRS_FOGSTART]));
    glUniform1f(d->u_fogend, float_state(r[D3DRS_FOGEND]));
    glUniform1f(d->u_fogdensity, float_state(r[D3DRS_FOGDENSITY]));
    color_uniform(d->u_fogcolor, r[D3DRS_FOGCOLOR]);
    glUniform1f(d->u_pointsize, float_state(r[D3DRS_POINTSIZE]));
    glUniform1f(d->u_zbias, r[D3DRS_ZBIAS] / 8388608.f);
    for (UINT i = 0; i < STAGES; ++i) {
        DWORD *s = d->ts[i];
        Texture *t = d->textures[i];
        glActiveTexture(GL_TEXTURE0 + i);
        if (t && !upload_texture(t))
            return D3DERR_INVALIDCALL;
        if (!t)
            glBindTexture(GL_TEXTURE_2D, 0);
        if (t) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, address_mode(s[D3DTSS_ADDRESSU]));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, address_mode(s[D3DTSS_ADDRESSV]));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                            s[D3DTSS_MAGFILTER] == D3DTEXF_POINT ? GL_NEAREST : GL_LINEAR);
            GLenum min = s[D3DTSS_MINFILTER] == D3DTEXF_POINT ? GL_NEAREST : GL_LINEAR;
            if (s[D3DTSS_MIPFILTER] != D3DTEXF_NONE && t->levels > 1)
                min = s[D3DTSS_MIPFILTER] == D3DTEXF_POINT
                          ? (min == GL_NEAREST ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_NEAREST)
                          : (min == GL_NEAREST ? GL_NEAREST_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
            glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, float_state(s[D3DTSS_MIPMAPLODBIAS]));
            UINT baselevel = s[D3DTSS_MAXMIPLEVEL] > t->lod ? s[D3DTSS_MAXMIPLEVEL] : t->lod;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, baselevel < t->levels ? baselevel : t->levels - 1);
            float border[] = {((s[D3DTSS_BORDERCOLOR] >> 16) & 255) / 255.f,
                              ((s[D3DTSS_BORDERCOLOR] >> 8) & 255) / 255.f, (s[D3DTSS_BORDERCOLOR] & 255) / 255.f,
                              (s[D3DTSS_BORDERCOLOR] >> 24) / 255.f};
            glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
        }
        static const GLfloat unit[16] = {[0] = 1, [5] = 1, [10] = 1, [15] = 1};
        glUniformMatrix4fv(d->u_texture_matrix[i], 1, GL_FALSE,
                           s[D3DTSS_TEXTURETRANSFORMFLAGS] ? &d->texture_matrix[i].m[0][0] : unit);
        glUniform1i(d->u_coord[i], s[D3DTSS_TEXCOORDINDEX]);
        glUniform1i(d->u_project[i],
                    s[D3DTSS_TEXTURETRANSFORMFLAGS] & D3DTTFF_PROJECTED ? s[D3DTSS_TEXTURETRANSFORMFLAGS] & 15 : 0);
        glUniform1i(d->u_enabled[i], t != NULL);
        glUniform1i(d->u_colorop[i], s[D3DTSS_COLOROP]);
        glUniform1i(d->u_alphaop[i], s[D3DTSS_ALPHAOP]);
        const UINT ca[] = {D3DTSS_COLORARG0, D3DTSS_COLORARG1, D3DTSS_COLORARG2},
                   aa[] = {D3DTSS_ALPHAARG0, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2};
        for (UINT j = 0; j < 3; ++j) {
            glUniform1i(d->u_carg[i][j], s[ca[j]]);
            glUniform1i(d->u_aarg[i][j], s[aa[j]]);
        }
    }
    glActiveTexture(GL_TEXTURE0);
    d->state_dirty = false;
    return gl_result("apply state");
}
/* Decode D3D's packed vertex format once, not twice for every draw. Shader
 * slots are position, diffuse, specular and up to two texture coordinates. */
static HRESULT WINAPI device_fvf(IDirect3DDevice8 *self, DWORD fvf)
{
    Device *d = (Device *)self;
    if (fvf == d->fvf)
        return D3D_OK;
    DWORD pos = fvf & D3DFVF_POSITION_MASK;
    UINT count = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    if ((pos != D3DFVF_XYZ && pos != D3DFVF_XYZRHW) || fvf & (D3DFVF_RESERVED0 | D3DFVF_PSIZE) || count > STAGES)
        return unsupported("programmable/unsupported vertex format");
    if (pos != (d->fvf & D3DFVF_POSITION_MASK))
        d->state_dirty = true;
    d->fvf = fvf;
    d->components[0] = pos == D3DFVF_XYZRHW ? 4 : 3;
    d->components[1] = fvf & D3DFVF_DIFFUSE ? 4 : 0;
    d->components[2] = fvf & D3DFVF_SPECULAR ? 4 : 0;
    static const BYTE dimensions[] = {2, 3, 4, 1};
    for (UINT i = 0; i < STAGES; ++i)
        d->components[3 + i] = i < count ? dimensions[(fvf >> (16 + i * 2)) & 3] : 0;
    UINT size = d->components[0] * sizeof(float) + (fvf & D3DFVF_NORMAL ? 12 : 0);
    for (UINT i = 1; i < SDL_arraysize(d->components); ++i) {
        d->offsets[i] = size;
        size += d->components[i] * (i <= 2 ? 1 : sizeof(float));
    }
    d->vertex_size = size;
    return D3D_OK;
}
static void defaults(Device *d)
{
    memset(d->rs, 0, sizeof(d->rs));
    memset(d->ts, 0, sizeof(d->ts));
    DWORD *r = d->rs;
    r[D3DRS_ZENABLE] = d->pp.EnableAutoDepthStencil ? D3DZB_TRUE : D3DZB_FALSE;
    r[D3DRS_FILLMODE] = D3DFILL_SOLID;
    r[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
    r[D3DRS_ZWRITEENABLE] = TRUE;
    r[D3DRS_LASTPIXEL] = TRUE;
    r[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    r[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    r[D3DRS_CULLMODE] = D3DCULL_CCW;
    r[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    r[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    r[D3DRS_FOGEND] = state_float(1);
    r[D3DRS_FOGDENSITY] = state_float(1);
    r[D3DRS_TEXTUREFACTOR] = 0xffffffff;
    r[D3DRS_STENCILFAIL] = r[D3DRS_STENCILZFAIL] = r[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
    r[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    r[D3DRS_STENCILMASK] = r[D3DRS_STENCILWRITEMASK] = 0xffffffff;
    r[D3DRS_CLIPPING] = TRUE;
    r[D3DRS_LIGHTING] = TRUE;
    r[D3DRS_COLORVERTEX] = TRUE;
    r[D3DRS_LOCALVIEWER] = TRUE;
    r[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
    r[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    r[D3DRS_POINTSIZE] = r[D3DRS_POINTSIZE_MIN] = state_float(1);
    r[D3DRS_POINTSIZE_MAX] = state_float(64);
    r[D3DRS_POINTSCALE_A] = state_float(1);
    r[D3DRS_MULTISAMPLEANTIALIAS] = TRUE;
    r[D3DRS_MULTISAMPLEMASK] = 0xffffffff;
    r[D3DRS_COLORWRITEENABLE] = 15;
    r[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    for (UINT i = 0; i < STAGES; ++i) {
        DWORD *s = d->ts[i];
        s[D3DTSS_COLOROP] = i ? D3DTOP_DISABLE : D3DTOP_MODULATE;
        s[D3DTSS_ALPHAOP] = i ? D3DTOP_DISABLE : D3DTOP_SELECTARG1;
        s[D3DTSS_COLORARG1] = s[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
        s[D3DTSS_COLORARG2] = s[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
        s[D3DTSS_COLORARG0] = s[D3DTSS_ALPHAARG0] = D3DTA_CURRENT;
        s[D3DTSS_TEXCOORDINDEX] = i;
        s[D3DTSS_ADDRESSU] = s[D3DTSS_ADDRESSV] = s[D3DTSS_ADDRESSW] = D3DTADDRESS_WRAP;
        s[D3DTSS_MAGFILTER] = s[D3DTSS_MINFILTER] = D3DTEXF_POINT;
        s[D3DTSS_MAXANISOTROPY] = 1;
        identity(&d->texture_matrix[i]);
    }
    identity(&d->world);
    identity(&d->view);
    identity(&d->projection);
    d->viewport = (D3DVIEWPORT8){0, 0, d->pp.BackBufferWidth, d->pp.BackBufferHeight, 0, 1};
    device_fvf((IDirect3DDevice8 *)d, D3DFVF_XYZ);
    d->scene = false;
    d->state_dirty = true;
}
static void fill_caps(D3DCAPS8 *c)
{
    memset(c, 0, sizeof(*c));
    c->DeviceType = D3DDEVTYPE_HAL;
    c->Caps2 = D3DCAPS2_CANRENDERWINDOWED;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_IMMEDIATE;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TEXTURESYSTEMMEMORY |
                 D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
                           D3DPMISCCAPS_COLORWRITEENABLE;
    c->RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_ZBIAS;
    c->ZCmpCaps = c->AlphaCmpCaps = 0xff;
    c->SrcBlendCaps = c->DestBlendCaps = 0x7ff;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
                   D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_PERSPECTIVE;
    c->TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                           D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
                            D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP | D3DLINECAPS_FOG;
    c->MaxTextureWidth = c->MaxTextureHeight = 2048;
    c->MaxTextureRepeat = 32768;
    c->MaxTextureAspectRatio = 2048;
    c->MaxAnisotropy = 1;
    c->MaxVertexW = 1e10f;
    c->StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT |
                     D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR;
    c->FVFCaps = STAGES;
    c->TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 |
                       D3DTEXOPCAPS_MODULATE | D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X | D3DTEXOPCAPS_ADD |
                       D3DTEXOPCAPS_ADDSIGNED | D3DTEXOPCAPS_ADDSIGNED2X | D3DTEXOPCAPS_SUBTRACT |
                       D3DTEXOPCAPS_ADDSMOOTH | D3DTEXOPCAPS_BLENDDIFFUSEALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHA |
                       D3DTEXOPCAPS_BLENDFACTORALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHAPM |
                       D3DTEXOPCAPS_BLENDCURRENTALPHA;
    c->MaxTextureBlendStages = c->MaxSimultaneousTextures = STAGES;
    c->MaxPointSize = 64;
    c->MaxPrimitiveCount = 0xffffff;
    c->MaxVertexIndex = 0xffffff;
    c->MaxStreams = 1;
    c->MaxStreamStride = 256;
}
static HRESULT WINAPI d3d_software(IDirect3D8 *self, void *fn) { return unsupported("software device registration"); }
static UINT WINAPI d3d_count(IDirect3D8 *self) { return 1; }
static HRESULT WINAPI d3d_identifier(IDirect3D8 *self, UINT adapter, DWORD flags, D3DADAPTER_IDENTIFIER8 *out)
{
    if (adapter || !out)
        return D3DERR_INVALIDCALL;
    memset(out, 0, sizeof(*out));
    snprintf(out->Driver, sizeof(out->Driver), "SDL2/OpenGL");
    snprintf(out->Description, sizeof(out->Description), "Native OpenGL fixed-function compatibility device");
    return D3D_OK;
}
/* These are logical modes of the host's resizable native window, not claims
 * about physical monitor timings. The retail enumeration requires 16/32 bit. */
static D3DFORMAT mode_format(UINT mode)
{
    return display_modes[mode].depth == 16 ? D3DFMT_R5G6B5 : D3DFMT_X8R8G8B8;
}
static UINT WINAPI d3d_mode_count(IDirect3D8 *self, UINT adapter)
{
    return adapter ? 0 : SDL_arraysize(display_modes);
}
static HRESULT WINAPI d3d_enum_mode(IDirect3D8 *self, UINT adapter, UINT mode, D3DDISPLAYMODE *out)
{
    if (!out || mode >= d3d_mode_count(self, adapter))
        return D3DERR_INVALIDCALL;
    const DisplayMode *m = &display_modes[mode];
    *out = (D3DDISPLAYMODE){m->width, m->height, 60, mode_format(mode)};
    return D3D_OK;
}
static HRESULT WINAPI d3d_display(IDirect3D8 *self, UINT adapter, D3DDISPLAYMODE *out)
{
    if (adapter || !out)
        return D3DERR_INVALIDCALL;
    SDL_DisplayMode m;
    if (SDL_GetDesktopDisplayMode(0, &m))
        return D3DERR_NOTAVAILABLE;
    *out = (D3DDISPLAYMODE){m.w, m.h, m.refresh_rate ? m.refresh_rate : 60, mode_format(host_settings.mode)};
    return D3D_OK;
}
static bool adapter_type(UINT adapter, D3DDEVTYPE type) { return !adapter && type == D3DDEVTYPE_HAL; }
static HRESULT WINAPI d3d_check_type(IDirect3D8 *self, UINT a, D3DDEVTYPE t, D3DFORMAT display, D3DFORMAT back,
                                     BOOL windowed)
{
    return adapter_type(a, t) && display_format(display) && display_format(back) ? D3D_OK : D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI d3d_check_format(IDirect3D8 *self, UINT a, D3DDEVTYPE t, D3DFORMAT display, DWORD usage,
                                       D3DRESOURCETYPE kind, D3DFORMAT format)
{
    if (!adapter_type(a, t) || !display_format(display))
        return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_DEPTHSTENCIL) && kind == D3DRTYPE_SURFACE)
        return depth_format(format) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))
        return D3DERR_NOTAVAILABLE;
    return (kind == D3DRTYPE_TEXTURE || kind == D3DRTYPE_SURFACE) && color_format(format) ? D3D_OK
                                                                                          : D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI d3d_multisample(IDirect3D8 *self, UINT a, D3DDEVTYPE t, D3DFORMAT f, BOOL win,
                                      D3DMULTISAMPLE_TYPE ms)
{
    return adapter_type(a, t) && display_format(f) && ms == D3DMULTISAMPLE_NONE ? D3D_OK : D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI d3d_depth_match(IDirect3D8 *self, UINT a, D3DDEVTYPE t, D3DFORMAT display, D3DFORMAT render,
                                      D3DFORMAT depth)
{
    return adapter_type(a, t) && display_format(display) && display_format(render) && depth_format(depth)
               ? D3D_OK
               : D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI d3d_caps(IDirect3D8 *self, UINT a, D3DDEVTYPE t, D3DCAPS8 *out)
{
    if (!adapter_type(a, t) || !out)
        return D3DERR_INVALIDCALL;
    fill_caps(out);
    return D3D_OK;
}
static HMONITOR WINAPI d3d_monitor(IDirect3D8 *self, UINT a) { return a ? NULL : (HMONITOR)(uintptr_t)1; }
static HRESULT configure_window(Device *d, D3DPRESENT_PARAMETERS *p)
{
    if (!p || !host_window || p->MultiSampleType != D3DMULTISAMPLE_NONE || p->BackBufferCount > 1 ||
        (p->BackBufferFormat != D3DFMT_UNKNOWN && !display_format(p->BackBufferFormat)) ||
        (p->EnableAutoDepthStencil && !depth_format(p->AutoDepthStencilFormat)))
        return D3DERR_INVALIDCALL;
    int w, h;
    SDL_GetWindowSize(host_window, &w, &h);
    if (!p->BackBufferWidth)
        p->BackBufferWidth = w;
    if (!p->BackBufferHeight)
        p->BackBufferHeight = h;
    if (!p->BackBufferWidth || !p->BackBufferHeight || p->BackBufferWidth > 16384 || p->BackBufferHeight > 16384)
        return D3DERR_INVALIDCALL;
    if (p->BackBufferFormat == D3DFMT_UNKNOWN)
        p->BackBufferFormat = mode_format(host_settings.mode);
    if (!p->BackBufferCount)
        p->BackBufferCount = 1;
    if (p->Windowed) {
        if (SDL_SetWindowFullscreen(host_window, 0))
            return D3DERR_NOTAVAILABLE;
        SDL_SetWindowSize(host_window, p->BackBufferWidth, p->BackBufferHeight);
    } else {
        /* Many displays expose no 4:3 modes. Keep the desktop unchanged. */
        if (SDL_SetWindowFullscreen(host_window, SDL_WINDOW_FULLSCREEN_DESKTOP))
            return D3DERR_NOTAVAILABLE;
    }
    d->pp = *p;
    return D3D_OK;
}
/* Preserve the retail pixel grid for RGB565 and for scaled fullscreen
 * presentation. Loading screens read and write the unscaled backbuffer. */
static bool configure_target(Device *d)
{
    if (d->framebuffer) {
        glDeleteFramebuffers(1, &d->framebuffer);
        glDeleteRenderbuffers(1, &d->color_buffer);
        glDeleteRenderbuffers(1, &d->depth_buffer);
        d->framebuffer = 0;
    }
    bool packed = d->pp.BackBufferFormat == D3DFMT_R5G6B5;
    if (!packed && d->pp.Windowed) return true;
    UINT width = d->pp.BackBufferWidth, height = d->pp.BackBufferHeight;
    glGenFramebuffers(1, &d->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, d->framebuffer);
    glGenRenderbuffers(1, &d->color_buffer);
    glBindRenderbuffer(GL_RENDERBUFFER, d->color_buffer);
    glRenderbufferStorage(GL_RENDERBUFFER, packed ? GL_RGB565 : GL_RGBA8, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, d->color_buffer);
    glGenRenderbuffers(1, &d->depth_buffer);
    glBindRenderbuffer(GL_RENDERBUFFER, d->depth_buffer);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, d->depth_buffer);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
           gl_result("game backbuffer") == D3D_OK;
}

static Surface *implicit_surface(Device *d, bool depth)
{
    Surface *s = new_object(sizeof(*s), O_SURFACE, d, &surface_vt);
    if (!s)
        return NULL;
    s->backbuffer = !depth;
    s->depth = depth;
    s->desc = (D3DSURFACE_DESC){.Format = depth ? d->pp.AutoDepthStencilFormat : d->pp.BackBufferFormat,
                                .Type = D3DRTYPE_SURFACE,
                                .Usage = depth ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET,
                                .Pool = D3DPOOL_DEFAULT,
                                .Size = d->pp.BackBufferWidth * d->pp.BackBufferHeight *
                                        (depth ? 4 : bytes_per_pixel(d->pp.BackBufferFormat)),
                                .MultiSampleType = D3DMULTISAMPLE_NONE,
                                .Width = d->pp.BackBufferWidth,
                                .Height = d->pp.BackBufferHeight};
    return s;
}
static HRESULT WINAPI d3d_create(IDirect3D8 *self, UINT a, D3DDEVTYPE t, HWND window, DWORD behavior,
                                 D3DPRESENT_PARAMETERS *p, IDirect3DDevice8 **out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = NULL;
    if (!adapter_type(a, t) || active)
        return D3DERR_NOTAVAILABLE;
    Device *d = new_object(sizeof(*d), O_DEVICE, NULL, &device_vt);
    if (!d)
        return E_OUTOFMEMORY;
    d->parent = (D3D *)self;
    object_addref(self);
    HRESULT hr = configure_window(d, p);
    if (FAILED(hr)) {
        object_release(d);
        return hr;
    }
    d->context = SDL_GL_CreateContext(host_window);
    if (!d->context || !make_current(d)) {
        host_log("video: OpenGL context failed: %s\n", host_detail(SDL_GetError()));
        object_release(d);
        return D3DERR_NOTAVAILABLE;
    }
#ifdef _WIN32
    if (!win_gl_load()) {
        host_log("video: %s\n", host_detail(SDL_GetError()));
        object_release(d);
        return D3DERR_NOTAVAILABLE;
    }
#endif
    GLint bits = 0;
    glGetIntegerv(GL_DEPTH_BITS, &bits);
    if (p->EnableAutoDepthStencil && bits < 16) {
        host_log("video: window has no usable depth buffer\n");
        object_release(d);
        return D3DERR_NOTAVAILABLE;
    }
    if (p->EnableAutoDepthStencil && p->AutoDepthStencilFormat == D3DFMT_D24S8) {
        glGetIntegerv(GL_STENCIL_BITS, &bits);
        if (bits < 8) {
            object_release(d);
            return D3DERR_NOTAVAILABLE;
        }
    }
    if (!create_program(d)) {
        object_release(d);
        return D3DERR_NOTAVAILABLE;
    }
    d->creation = (D3DDEVICE_CREATION_PARAMETERS){a, t, window, behavior};
    fill_caps(&d->caps);
    GLint texsize = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &texsize);
    if (texsize > 0 && texsize < 2048)
        d->caps.MaxTextureWidth = d->caps.MaxTextureHeight = texsize;
    d->backbuffer = implicit_surface(d, false);
    if (p->EnableAutoDepthStencil)
        d->depth = implicit_surface(d, true);
    if (!d->backbuffer || (p->EnableAutoDepthStencil && !d->depth)) {
        object_release(d);
        return E_OUTOFMEMORY;
    }
    defaults(d);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glDisable(GL_SCISSOR_TEST);
    if (!configure_target(d)) {
        object_release(d);
        return unsupported("game render target");
    }
    SDL_GL_SetSwapInterval(p->FullScreen_PresentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE ? 0 : 1);
    active = d;
    *out = (IDirect3DDevice8 *)d;
    host_log("video: native GL D3D8 device %ux%ux%d, %s; texture %u-bit detail %u\n",
             p->BackBufferWidth, p->BackBufferHeight, bytes_per_pixel(p->BackBufferFormat) * 8,
             (const char *)glGetString(GL_RENDERER), *(BYTE *)0x8b2326, *(unsigned *)0x8b2330);
    host_log("Advanced: %s, intro=%u hardware-mixing=%u 3D-sound=%u fog=%u multitexture=%u billboards=%u\n",
             p->Windowed ? "windowed" : "fullscreen", !*(BYTE *)0x8b25c8, *(BYTE *)0x8af238,
             !*(BYTE *)0x8af239, *(BYTE *)0x8b2334, *(BYTE *)0x8b2336, *(BYTE *)0x8b2335);
    return D3D_OK;
}

static HRESULT WINAPI resource_device(void *self, IDirect3DDevice8 **out)
{
    Object *o = self;
    if (!out || !o->device)
        return D3DERR_INVALIDCALL;
    object_addref(o->device);
    *out = (IDirect3DDevice8 *)o->device;
    return D3D_OK;
}
static HRESULT WINAPI resource_set_private(void *self, REFGUID guid, const void *data, DWORD size, DWORD flags)
{
    return unsupported("resource private data");
}
static HRESULT WINAPI resource_get_private(void *self, REFGUID guid, void *data, DWORD *size)
{
    return D3DERR_NOTFOUND;
}
static HRESULT WINAPI resource_free_private(void *self, REFGUID guid) { return D3DERR_NOTFOUND; }
static DWORD WINAPI resource_priority(void *self, DWORD value)
{
    Object *o = self;
    DWORD *p = o->kind == O_TEXTURE ? &((Texture *)o)->priority : &((Buffer *)o)->priority;
    DWORD old = *p;
    *p = value;
    return old;
}
static DWORD WINAPI resource_get_priority(void *self)
{
    Object *o = self;
    return o->kind == O_TEXTURE ? ((Texture *)o)->priority : ((Buffer *)o)->priority;
}
static void WINAPI resource_preload(void *self)
{
    Object *o = self;
    if (o->kind == O_TEXTURE) {
        if (!make_current(o->device) || !upload_texture(self))
            host_fail("cannot preload Direct3D texture");
        o->device->state_dirty = true;
    }
    /* Vertex/index data is already resident in host memory. */
}
static D3DRESOURCETYPE WINAPI resource_type(void *self)
{
    switch (((Object *)self)->kind) {
    case O_TEXTURE:
        return D3DRTYPE_TEXTURE;
    case O_VERTEX:
        return D3DRTYPE_VERTEXBUFFER;
    case O_INDEX:
        return D3DRTYPE_INDEXBUFFER;
    default:
        return D3DRTYPE_SURFACE;
    }
}
static DWORD WINAPI texture_lod(IDirect3DTexture8 *self, DWORD lod)
{
    Texture *t = (Texture *)self;
    DWORD old = t->lod;
    t->lod = lod < t->levels ? lod : t->levels - 1;
    if (t->o.device)
        t->o.device->state_dirty = true;
    return old;
}
static DWORD WINAPI texture_get_lod(IDirect3DTexture8 *self) { return ((Texture *)self)->lod; }
static DWORD WINAPI texture_levels(IDirect3DTexture8 *self) { return ((Texture *)self)->levels; }
static HRESULT WINAPI texture_desc(IDirect3DTexture8 *self, UINT level, D3DSURFACE_DESC *out)
{
    Texture *t = (Texture *)self;
    if (!out || level >= t->levels)
        return D3DERR_INVALIDCALL;
    level_desc(t, level, out);
    return D3D_OK;
}
static HRESULT WINAPI texture_surface(IDirect3DTexture8 *self, UINT level, IDirect3DSurface8 **out)
{
    Texture *t = (Texture *)self;
    if (!out || level >= t->levels)
        return D3DERR_INVALIDCALL;
    *out = NULL;
    Surface *s = new_object(sizeof(*s), O_SURFACE, t->o.device, &surface_vt);
    if (!s)
        return E_OUTOFMEMORY;
    s->texture = t;
    s->level = level;
    object_addref(t);
    level_desc(t, level, &s->desc);
    *out = (IDirect3DSurface8 *)s;
    return D3D_OK;
}
static HRESULT WINAPI texture_lock(IDirect3DTexture8 *self, UINT level, D3DLOCKED_RECT *out, const RECT *rect,
                                   DWORD flags)
{
    Texture *t = (Texture *)self;
    if (level >= t->levels)
        return D3DERR_INVALIDCALL;
    HRESULT hr = level_lock(&t->level[level], t->format, out, rect, flags);
    /* A bound texture cannot be drawn while locked, even on a redundant bind. */
    Device *d = t->o.device;
    if (SUCCEEDED(hr) && d && (d->textures[0] == t || d->textures[1] == t))
        d->state_dirty = true;
    return hr;
}
static HRESULT WINAPI texture_unlock(IDirect3DTexture8 *self, UINT level)
{
    Texture *t = (Texture *)self;
    if (level >= t->levels)
        return D3DERR_INVALIDCALL;
    HRESULT hr = level_unlock(&t->level[level]);
    if (t->o.device)
        t->o.device->state_dirty = true;
    return hr;
}
static HRESULT WINAPI texture_dirty(IDirect3DTexture8 *self, const RECT *r)
{
    Texture *t = (Texture *)self;
    for (UINT i = 0; i < t->levels; ++i)
        t->level[i].dirty = true;
    if (t->o.device)
        t->o.device->state_dirty = true;
    return D3D_OK;
}
static HRESULT WINAPI device_texture(IDirect3DDevice8 *self, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT format,
                                     D3DPOOL pool, IDirect3DTexture8 **out)
{
    Device *d = (Device *)self;
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = NULL;
    if (!w || !h || w > d->caps.MaxTextureWidth || h > d->caps.MaxTextureHeight || !color_format(format) ||
        pool > D3DPOOL_SCRATCH)
        return D3DERR_INVALIDCALL;
    if (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))
        return unsupported("render-to-texture");
    UINT maxlevels = 1;
    for (UINT a = w, b = h; a > 1 || b > 1; ++maxlevels) {
        if (a > 1)
            a >>= 1;
        if (b > 1)
            b >>= 1;
    }
    if (!levels)
        levels = maxlevels;
    if (levels > maxlevels || levels > LEVELS)
        return D3DERR_INVALIDCALL;
    Texture *t = new_object(sizeof(*t), O_TEXTURE, d, &texture_vt);
    if (!t)
        return E_OUTOFMEMORY;
    t->format = format;
    t->pool = pool;
    t->usage = usage;
    t->levels = levels;
    for (UINT i = 0; i < levels; ++i) {
        if (!level_alloc(&t->level[i], w, h, format)) {
            object_release(t);
            return E_OUTOFMEMORY;
        }
        if (w > 1)
            w >>= 1;
        if (h > 1)
            h >>= 1;
    }
    *out = (IDirect3DTexture8 *)t;
    return D3D_OK;
}
static HRESULT buffer_create(Device *d, UINT length, DWORD usage, DWORD fvf, D3DFORMAT format, D3DPOOL pool, bool index,
                             void **out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = NULL;
    if (!length || pool > D3DPOOL_SYSTEMMEM || (index && format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32))
        return D3DERR_INVALIDCALL;
    Buffer *b = new_object(sizeof(*b), index ? O_INDEX : O_VERTEX, d, index ? (void *)&index_vt : (void *)&vertex_vt);
    if (!b)
        return E_OUTOFMEMORY;
    b->data = malloc(length);
    if (!b->data) {
        object_release(b);
        return E_OUTOFMEMORY;
    }
    b->size = length;
    b->usage = usage;
    b->fvf = fvf;
    b->format = format;
    b->pool = pool;
    *out = b;
    return D3D_OK;
}
static HRESULT WINAPI device_vertex(IDirect3DDevice8 *self, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
                                    IDirect3DVertexBuffer8 **out)
{
    return buffer_create((Device *)self, length, usage, fvf, D3DFMT_VERTEXDATA, pool, false, (void **)out);
}
static HRESULT WINAPI device_index(IDirect3DDevice8 *self, UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                                   IDirect3DIndexBuffer8 **out)
{
    return buffer_create((Device *)self, length, usage, 0, format, pool, true, (void **)out);
}
static HRESULT WINAPI buffer_lock(void *self, UINT offset, UINT size, BYTE **out, DWORD flags)
{
    Buffer *b = self;
    if (!out || b->locked || offset > b->size || size > b->size - offset)
        return D3DERR_INVALIDCALL;
    *out = b->data + offset;
    b->locked = true;
    return D3D_OK;
}
static HRESULT WINAPI buffer_unlock(void *self)
{
    Buffer *b = self;
    if (!b->locked)
        return D3DERR_INVALIDCALL;
    b->locked = false;
    return D3D_OK;
}
static HRESULT WINAPI vertex_desc(IDirect3DVertexBuffer8 *self, D3DVERTEXBUFFER_DESC *out)
{
    Buffer *b = (Buffer *)self;
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = (D3DVERTEXBUFFER_DESC){D3DFMT_VERTEXDATA, D3DRTYPE_VERTEXBUFFER, b->usage, b->pool, b->size, b->fvf};
    return D3D_OK;
}
static HRESULT WINAPI index_desc(IDirect3DIndexBuffer8 *self, D3DINDEXBUFFER_DESC *out)
{
    Buffer *b = (Buffer *)self;
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = (D3DINDEXBUFFER_DESC){b->format, D3DRTYPE_INDEXBUFFER, b->usage, b->pool, b->size};
    return D3D_OK;
}
static HRESULT WINAPI surface_desc(IDirect3DSurface8 *self, D3DSURFACE_DESC *out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = ((Surface *)self)->desc;
    return D3D_OK;
}
static HRESULT WINAPI surface_container(IDirect3DSurface8 *self, REFIID iid, void **out)
{
    Surface *s = (Surface *)self;
    if (!out)
        return E_POINTER;
    *out = NULL;
    return s->texture    ? object_query(s->texture, iid, out)
           : s->o.device ? object_query(s->o.device, iid, out)
                         : E_NOINTERFACE;
}
static HRESULT read_surface(Surface *s, GLenum buffer)
{
    if (!s->o.device || !make_current(s->o.device))
        return D3DERR_DEVICELOST;
    bool packed = s->desc.Format == D3DFMT_R5G6B5;
    if (!packed && s->desc.Format != D3DFMT_A8R8G8B8 && s->desc.Format != D3DFMT_X8R8G8B8)
        return unsupported("framebuffer readback format");
    if (!s->image.data && !level_alloc(&s->image, s->desc.Width, s->desc.Height, s->desc.Format))
        return E_OUTOFMEMORY;
    int w, h;
    Device *d = s->o.device;
    target_size(d, &w, &h);
    if (w != (int)s->desc.Width || h != (int)s->desc.Height)
        return unsupported("scaled framebuffer readback");
    if (d->framebuffer && buffer == GL_FRONT) glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(d->framebuffer && buffer == GL_BACK ? GL_COLOR_ATTACHMENT0 : buffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    /* Read rows directly into top-down D3D storage; no full-frame temporary. */
    for (UINT y = 0; y < s->desc.Height; ++y)
        glReadPixels(0, s->desc.Height - 1 - y, s->desc.Width, 1, packed ? GL_RGB : GL_BGRA,
                     packed ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE, s->image.data + y * s->image.pitch);
    if (buffer == GL_FRONT) {
        glReadBuffer(GL_BACK);
        if (d->framebuffer) glBindFramebuffer(GL_READ_FRAMEBUFFER, d->framebuffer);
    }
    return gl_result("surface readback");
}
static HRESULT WINAPI surface_lock(IDirect3DSurface8 *self, D3DLOCKED_RECT *out, const RECT *r, DWORD flags)
{
    Surface *s = (Surface *)self;
    if (s->texture)
        return texture_lock((IDirect3DTexture8 *)s->texture, s->level, out, r, flags);
    if (s->depth)
        return D3DERR_INVALIDCALL;
    if (s->backbuffer) {
        if (!(flags & D3DLOCK_READONLY))
            return unsupported("writable backbuffer locking");
        HRESULT hr = read_surface(s, GL_BACK);
        if (FAILED(hr))
            return hr;
    }
    return level_lock(&s->image, s->desc.Format, out, r, flags);
}
static HRESULT WINAPI surface_unlock(IDirect3DSurface8 *self)
{
    Surface *s = (Surface *)self;
    return s->texture ? texture_unlock((IDirect3DTexture8 *)s->texture, s->level) : level_unlock(&s->image);
}
static HRESULT WINAPI device_image(IDirect3DDevice8 *self, UINT w, UINT h, D3DFORMAT format, IDirect3DSurface8 **out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = NULL;
    if (!color_format(format))
        return D3DERR_INVALIDCALL;
    Surface *s = new_object(sizeof(*s), O_SURFACE, (Device *)self, &surface_vt);
    if (!s)
        return E_OUTOFMEMORY;
    if (!level_alloc(&s->image, w, h, format)) {
        object_release(s);
        return E_OUTOFMEMORY;
    }
    s->desc =
        (D3DSURFACE_DESC){format, D3DRTYPE_SURFACE, 0, D3DPOOL_SYSTEMMEM, s->image.size, D3DMULTISAMPLE_NONE, w, h};
    *out = (IDirect3DSurface8 *)s;
    return D3D_OK;
}
static Level *surface_level(Surface *s) { return s->texture ? &s->texture->level[s->level] : &s->image; }
static HRESULT WINAPI device_copy(IDirect3DDevice8 *self, IDirect3DSurface8 *src, const RECT *rects, UINT count,
                                  IDirect3DSurface8 *dst, const POINT *points)
{
    Surface *s = (Surface *)src, *t = (Surface *)dst;
    if (!s || !t || s == t || s->depth || t->depth || s->desc.Format != t->desc.Format)
        return D3DERR_INVALIDCALL;
    if (t->backbuffer) {
        /* The loading screens use a full-size image surface as CPU staging:
         * CopyRects(back, image), LockRect, convert TGA, CopyRects(image, back).
         * The destination is the GL backbuffer, not the cached readback. */
        Level *level = surface_level(s);
        if (count || rects || points || !level->data || level->locked || level->width != t->desc.Width ||
            level->height != t->desc.Height || (t->desc.Format != D3DFMT_X8R8G8B8 &&
            t->desc.Format != D3DFMT_A8R8G8B8 && t->desc.Format != D3DFMT_R5G6B5))
            return D3DERR_INVALIDCALL;
        Device *d = (Device *)self;
        if (!make_current(d)) return D3DERR_DEVICELOST;
        glUseProgram(0);
        glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_PIXEL_MODE_BIT | GL_CURRENT_BIT);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        if (host_splash) {
            int w, h;
            target_size(d, &w, &h);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glWindowPos2i((w - SPLASH_WIDTH) / 2, (h - SPLASH_HEIGHT) / 2 + SPLASH_HEIGHT);
        } else glWindowPos2i(0, level->height);
        glPixelZoom(1, -1);
        bool packed = t->desc.Format == D3DFMT_R5G6B5;
        glDrawPixels(level->width, level->height, packed ? GL_RGB : GL_BGRA,
                     packed ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE, level->data);
        glPopAttrib();
        glUseProgram(d->program);
        return gl_result("CopyRects to backbuffer");
    }
    if (s->backbuffer) {
        /* The loader replaces every staging pixel; no readback is needed. */
        if (host_splash && !count && !rects && !points) return D3D_OK;
        HRESULT hr = read_surface(s, GL_BACK);
        if (FAILED(hr))
            return hr;
    }
    Level *a = surface_level(s), *b = surface_level(t);
    int bpp = bytes_per_pixel(s->desc.Format);
    if (!a->data || !b->data || a->locked || b->locked || !bpp)
        return D3DERR_INVALIDCALL;
    RECT full = {0, 0, a->width, a->height};
    if (!count) {
        count = 1;
        rects = &full;
    }
    if (!rects)
        return D3DERR_INVALIDCALL;
    for (UINT i = 0; i < count; ++i) {
        RECT r = rects[i];
        POINT p = points ? points[i] : (POINT){0, 0};
        if (r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top || (UINT)r.right > a->width ||
            (UINT)r.bottom > a->height || p.x < 0 || p.y < 0 || (uint64_t)p.x + r.right - r.left > b->width ||
            (uint64_t)p.y + r.bottom - r.top > b->height)
            return D3DERR_INVALIDCALL;
        for (LONG y = 0; y < r.bottom - r.top; ++y)
            memcpy(b->data + (p.y + y) * b->pitch + p.x * bpp, a->data + (r.top + y) * a->pitch + r.left * bpp,
                   (r.right - r.left) * bpp);
    }
    b->dirty = true;
    ((Device *)self)->state_dirty = true;
    return D3D_OK;
}
static HRESULT WINAPI device_update(IDirect3DDevice8 *self, IDirect3DBaseTexture8 *source, IDirect3DBaseTexture8 *dest)
{
    Texture *s = (Texture *)source, *t = (Texture *)dest;
    if (!s || !t || s->o.kind != O_TEXTURE || t->o.kind != O_TEXTURE || s == t || s->format != t->format ||
        s->levels < t->levels)
        return D3DERR_INVALIDCALL;
    UINT offset = 0;
    while (offset < s->levels &&
           (s->level[offset].width != t->level[0].width || s->level[offset].height != t->level[0].height))
        ++offset;
    if (offset + t->levels > s->levels)
        return D3DERR_INVALIDCALL;
    for (UINT i = 0; i < t->levels; ++i) {
        Level *a = &s->level[i + offset], *b = &t->level[i];
        if (a->locked || b->locked || a->size != b->size)
            return D3DERR_INVALIDCALL;
    }
    for (UINT i = 0; i < t->levels; ++i) {
        memcpy(t->level[i].data, s->level[i + offset].data, t->level[i].size);
        t->level[i].dirty = true;
    }
    ((Device *)self)->state_dirty = true;
    return D3D_OK;
}
static HRESULT WINAPI device_front(IDirect3DDevice8 *self, IDirect3DSurface8 *dest)
{
    Surface *s = (Surface *)dest;
    Device *d = (Device *)self;
    if (!s || s->texture || s->depth || s->backbuffer || s->desc.Width != d->pp.BackBufferWidth ||
        s->desc.Height != d->pp.BackBufferHeight)
        return D3DERR_INVALIDCALL;
    return read_surface(s, GL_FRONT);
}
static HRESULT WINAPI device_cooperative(IDirect3DDevice8 *self)
{
    return make_current((Device *)self) ? D3D_OK : D3DERR_DEVICELOST;
}
static UINT WINAPI device_memory(IDirect3DDevice8 *self)
{
    /* CPU-backed resources have no separate video-memory heap. This is a
     * conservative allocation budget, not a fabricated driver measurement. */
    return 128u * 1024u * 1024u;
}
static HRESULT WINAPI device_discard(IDirect3DDevice8 *self, DWORD bytes)
{
    Device *d = (Device *)self;
    if (!make_current(d))
        return D3DERR_DEVICELOST;
    for (Object *o = objects; o; o = o->next)
        if (o->kind == O_TEXTURE && o->device == d && ((Texture *)o)->pool == D3DPOOL_MANAGED) {
            Texture *t = (Texture *)o;
            if (t->name) {
                glDeleteTextures(1, &t->name);
                t->name = 0;
            }
            for (UINT i = 0; i < t->levels; ++i) {
                t->level[i].dirty = true;
                t->level[i].uploaded = false;
            }
        }
    d->state_dirty = true;
    return gl_result("discard managed textures");
}
static HRESULT WINAPI device_parent(IDirect3DDevice8 *self, IDirect3D8 **out)
{
    Device *d = (Device *)self;
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = (IDirect3D8 *)d->parent;
    object_addref(*out);
    return D3D_OK;
}
static HRESULT WINAPI device_caps(IDirect3DDevice8 *self, D3DCAPS8 *out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = ((Device *)self)->caps;
    return D3D_OK;
}
static HRESULT WINAPI device_display(IDirect3DDevice8 *self, D3DDISPLAYMODE *out)
{
    Device *d = (Device *)self;
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = (D3DDISPLAYMODE){d->pp.BackBufferWidth, d->pp.BackBufferHeight, d->pp.FullScreen_RefreshRateInHz,
                            d->pp.BackBufferFormat};
    return D3D_OK;
}
static HRESULT WINAPI device_creation(IDirect3DDevice8 *self, D3DDEVICE_CREATION_PARAMETERS *out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = ((Device *)self)->creation;
    return D3D_OK;
}
static HRESULT WINAPI device_reset(IDirect3DDevice8 *self, D3DPRESENT_PARAMETERS *p)
{
    Device *d = (Device *)self;
    if (d->scene)
        return D3DERR_INVALIDCALL;
    HRESULT hr = configure_window(d, p);
    if (FAILED(hr))
        return hr;
    if (!make_current(d) || !configure_target(d)) return D3DERR_NOTAVAILABLE;
    for (UINT i = 0; i < STAGES; ++i)
        replace_object((void **)&d->textures[i], NULL);
    replace_object((void **)&d->stream, NULL);
    replace_object((void **)&d->indices, NULL);
    if (d->backbuffer)
        object_release(d->backbuffer);
    if (d->depth)
        object_release(d->depth);
    d->backbuffer = implicit_surface(d, false);
    d->depth = p->EnableAutoDepthStencil ? implicit_surface(d, true) : NULL;
    if (!d->backbuffer || (p->EnableAutoDepthStencil && !d->depth))
        return E_OUTOFMEMORY;
    defaults(d);
    return D3D_OK;
}
static HRESULT WINAPI device_present(IDirect3DDevice8 *self, const RECT *src, const RECT *dst, HWND window,
                                     const RGNDATA *dirty)
{
    Device *d = (Device *)self;
    if (d->scene || !make_current(d))
        return D3DERR_INVALIDCALL;
    if (src || dst || dirty || (window && window != d->creation.hFocusWindow && window != d->pp.hDeviceWindow))
        return unsupported("partial/redirected presentation");
    if (d->framebuffer) {
        int w, h;
        SDL_GL_GetDrawableSize(host_window, &w, &h);
        int bw = d->pp.BackBufferWidth, bh = d->pp.BackBufferHeight;
        /* Fullscreen can be larger or smaller than the selected game mode.
         * Center the unscaled backbuffer and let GL clip the black margins. */
        SDL_Rect view = host_splash ? (SDL_Rect){(w - bw) / 2, (h - bh) / 2, bw, bh} : host_game_view(w, h);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        if (view.w != w || view.h != h) {
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        int bottom = h - view.y - view.h;
        glBlitFramebuffer(0, 0, d->pp.BackBufferWidth, d->pp.BackBufferHeight,
                          view.x, bottom, view.x + view.w, bottom + view.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d->framebuffer);
    }
    if (host_splash) {
        host_splash = false;
        d->state_dirty = true;
    }
    glFlush();
    HRESULT hr = gl_result("Present");
    if (FAILED(hr))
        return hr;
    host_presented();
    SDL_GL_SwapWindow(host_window);
    return D3D_OK;
}
static HRESULT WINAPI device_backbuffer(IDirect3DDevice8 *self, UINT index, D3DBACKBUFFER_TYPE type,
                                        IDirect3DSurface8 **out)
{
    Device *d = (Device *)self;
    if (!out || index || type != D3DBACKBUFFER_TYPE_MONO)
        return D3DERR_INVALIDCALL;
    object_addref(d->backbuffer);
    *out = (IDirect3DSurface8 *)d->backbuffer;
    return D3D_OK;
}
static HRESULT WINAPI device_target(IDirect3DDevice8 *self, IDirect3DSurface8 *target, IDirect3DSurface8 *depth)
{
    Device *d = (Device *)self;
    if ((target && target != (IDirect3DSurface8 *)d->backbuffer) || depth != (IDirect3DSurface8 *)d->depth)
        return unsupported("offscreen render targets");
    return D3D_OK;
}
static HRESULT WINAPI device_get_target(IDirect3DDevice8 *self, IDirect3DSurface8 **out)
{
    return device_backbuffer(self, 0, D3DBACKBUFFER_TYPE_MONO, out);
}
static HRESULT WINAPI device_get_depth(IDirect3DDevice8 *self, IDirect3DSurface8 **out)
{
    Device *d = (Device *)self;
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = (IDirect3DSurface8 *)d->depth;
    if (!d->depth)
        return D3DERR_NOTFOUND;
    object_addref(d->depth);
    return D3D_OK;
}
static HRESULT WINAPI device_begin(IDirect3DDevice8 *self)
{
    Device *d = (Device *)self;
    if (d->scene)
        return D3DERR_INVALIDCALL;
    if (!make_current(d))
        return D3DERR_DEVICELOST;
    d->scene = true;
    return D3D_OK;
}
static HRESULT WINAPI device_end(IDirect3DDevice8 *self)
{
    Device *d = (Device *)self;
    if (!d->scene)
        return D3DERR_INVALIDCALL;
    d->scene = false;
    return D3D_OK;
}
static HRESULT WINAPI device_clear(IDirect3DDevice8 *self, DWORD count, const D3DRECT *rects, DWORD flags,
                                   D3DCOLOR color, float z, DWORD stencil)
{
    Device *d = (Device *)self;
    if ((count && !rects) || !(flags & 7) || (flags & ~7) || !make_current(d))
        return D3DERR_INVALIDCALL;
    if ((flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && !d->depth)
        return D3DERR_INVALIDCALL;
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(~0u);
    glClearColor(((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f,
                 (color >> 24) / 255.f);
    glClearDepth(z);
    glClearStencil(stencil);
    GLbitfield bits = (flags & D3DCLEAR_TARGET ? GL_COLOR_BUFFER_BIT : 0) |
                      (flags & D3DCLEAR_ZBUFFER ? GL_DEPTH_BUFFER_BIT : 0) |
                      (flags & D3DCLEAR_STENCIL ? GL_STENCIL_BUFFER_BIT : 0);
    int w, h;
    target_size(d, &w, &h);
    glEnable(GL_SCISSOR_TEST);
    D3DRECT viewport = {d->viewport.X, d->viewport.Y, d->viewport.X + d->viewport.Width,
                        d->viewport.Y + d->viewport.Height};
    if (!count) {
        count = 1;
        rects = &viewport;
    }
    for (DWORD i = 0; i < count; ++i) {
        LONG x1 = rects[i].x1 > viewport.x1 ? rects[i].x1 : viewport.x1,
             y1 = rects[i].y1 > viewport.y1 ? rects[i].y1 : viewport.y1;
        LONG x2 = rects[i].x2 < viewport.x2 ? rects[i].x2 : viewport.x2,
             y2 = rects[i].y2 < viewport.y2 ? rects[i].y2 : viewport.y2;
        if (x2 <= x1 || y2 <= y1)
            continue;
        glScissor((uint64_t)x1 * w / d->pp.BackBufferWidth, h - (uint64_t)y2 * h / d->pp.BackBufferHeight,
                  (uint64_t)(x2 - x1) * w / d->pp.BackBufferWidth, (uint64_t)(y2 - y1) * h / d->pp.BackBufferHeight);
        glClear(bits);
    }
    glDisable(GL_SCISSOR_TEST);
    d->state_dirty = true;
    return gl_result("Clear");
}
static D3DMATRIX *matrix_for(Device *d, D3DTRANSFORMSTATETYPE state)
{
    if (state == D3DTS_WORLD)
        return &d->world;
    if (state == D3DTS_VIEW)
        return &d->view;
    if (state == D3DTS_PROJECTION)
        return &d->projection;
    if (state >= D3DTS_TEXTURE0 && state < D3DTS_TEXTURE0 + STAGES)
        return &d->texture_matrix[state - D3DTS_TEXTURE0];
    return NULL;
}
static HRESULT WINAPI device_transform(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE state, const D3DMATRIX *m)
{
    Device *d = (Device *)self;
    D3DMATRIX *dst = matrix_for(d, state);
    if (!dst || !m)
        return D3DERR_INVALIDCALL;
    if (memcmp(dst, m, sizeof(*m))) {
        *dst = *m;
        if (state == D3DTS_WORLD) d->world_dirty = true;
        else d->state_dirty = true;
    }
    return D3D_OK;
}
static HRESULT WINAPI device_get_transform(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE state, D3DMATRIX *m)
{
    D3DMATRIX *src = matrix_for((Device *)self, state);
    if (!src || !m)
        return D3DERR_INVALIDCALL;
    *m = *src;
    return D3D_OK;
}
static HRESULT WINAPI device_multiply(IDirect3DDevice8 *self, D3DTRANSFORMSTATETYPE state, const D3DMATRIX *m)
{
    Device *d = (Device *)self;
    D3DMATRIX *dst = matrix_for(d, state), result;
    if (!dst || !m)
        return D3DERR_INVALIDCALL;
    for (UINT i = 0; i < 4; ++i)
        for (UINT j = 0; j < 4; ++j) {
            result.m[i][j] = 0;
            for (UINT k = 0; k < 4; ++k)
                result.m[i][j] += m->m[i][k] * dst->m[k][j];
        }
    return device_transform(self, state, &result);
}
static HRESULT WINAPI device_viewport(IDirect3DDevice8 *self, const D3DVIEWPORT8 *v)
{
    Device *d = (Device *)self;
    if (!v || !v->Width || !v->Height || v->X > d->pp.BackBufferWidth || v->Y > d->pp.BackBufferHeight ||
        v->Width > d->pp.BackBufferWidth - v->X || v->Height > d->pp.BackBufferHeight - v->Y || v->MinZ < 0 ||
        v->MaxZ > 1 || v->MinZ > v->MaxZ)
        return D3DERR_INVALIDCALL;
    d->viewport = *v;
    d->state_dirty = true;
    return D3D_OK;
}
static HRESULT WINAPI device_get_viewport(IDirect3DDevice8 *self, D3DVIEWPORT8 *v)
{
    if (!v)
        return D3DERR_INVALIDCALL;
    *v = ((Device *)self)->viewport;
    return D3D_OK;
}
static HRESULT WINAPI device_state(IDirect3DDevice8 *self, D3DRENDERSTATETYPE state, DWORD value)
{
    Device *d = (Device *)self;
    if ((unsigned)state >= STATES)
        return D3DERR_INVALIDCALL;
    switch (state) {
    case D3DRS_ZENABLE:
        if (value > D3DZB_TRUE)
            return unsupported("W buffering");
        break;
    case D3DRS_FILLMODE:
    case D3DRS_CULLMODE:
        if (value < 1 || value > 3)
            return D3DERR_INVALIDCALL;
        break;
    case D3DRS_SHADEMODE:
        if (value != D3DSHADE_GOURAUD)
            return unsupported("flat shading");
        break;
    case D3DRS_SRCBLEND:
    case D3DRS_DESTBLEND:
        if (value < 1 || value > 13)
            return D3DERR_INVALIDCALL;
        break;
    case D3DRS_ZFUNC:
    case D3DRS_ALPHAFUNC:
    case D3DRS_STENCILFUNC:
    case D3DRS_STENCILFAIL:
    case D3DRS_STENCILZFAIL:
    case D3DRS_STENCILPASS:
        if (value < 1 || value > 8)
            return D3DERR_INVALIDCALL;
        break;
    case D3DRS_BLENDOP:
        if (value < 1 || value > 5)
            return D3DERR_INVALIDCALL;
        break;
    case D3DRS_FOGTABLEMODE:
        if (value)
            return unsupported("table fog");
        break;
    case D3DRS_FOGVERTEXMODE:
        if (value > 3)
            return D3DERR_INVALIDCALL;
        break;
    case D3DRS_LIGHTING:
        if (value)
            return unsupported("fixed-function lighting");
        break;
    case D3DRS_RANGEFOGENABLE:
    case D3DRS_CLIPPLANEENABLE:
    case D3DRS_VERTEXBLEND:
    case D3DRS_INDEXEDVERTEXBLENDENABLE:
    case D3DRS_POINTSPRITEENABLE:
    case D3DRS_POINTSCALEENABLE:
    case D3DRS_SOFTWAREVERTEXPROCESSING:
        if (value)
            return unsupported("extended vertex processing");
        break;
    case D3DRS_WRAP0:
    case D3DRS_WRAP1:
    case D3DRS_WRAP2:
    case D3DRS_WRAP3:
    case D3DRS_WRAP4:
    case D3DRS_WRAP5:
    case D3DRS_WRAP6:
    case D3DRS_WRAP7:
        if (value)
            return unsupported("per-vertex texture wrapping");
        break;
    case D3DRS_CLIPPING:
        /* A D3D8 hint that the caller has already clipped these vertices.
         * The viewport always limits rasterization, including XYZRHW UI. */
        break;
    case D3DRS_MULTISAMPLEMASK:
        if (value != 0xffffffff)
            return unsupported("multisample mask");
        break;
    case D3DRS_ZWRITEENABLE:
    case D3DRS_ALPHATESTENABLE:
    case D3DRS_ALPHAREF:
    case D3DRS_DITHERENABLE:
    case D3DRS_ALPHABLENDENABLE:
    case D3DRS_FOGENABLE:
    case D3DRS_SPECULARENABLE:
    case D3DRS_FOGCOLOR:
    case D3DRS_FOGSTART:
    case D3DRS_FOGEND:
    case D3DRS_FOGDENSITY:
    case D3DRS_ZBIAS:
    case D3DRS_STENCILENABLE:
    case D3DRS_STENCILREF:
    case D3DRS_STENCILMASK:
    case D3DRS_STENCILWRITEMASK:
    case D3DRS_TEXTUREFACTOR:
    case D3DRS_COLORWRITEENABLE:
    case D3DRS_EDGEANTIALIAS:
    case D3DRS_POINTSIZE:
        break;
    /* These affect lighting, tessellation, multisampling, or clipping hints,
     * all inactive in this prelit, single-sample, non-patch pipeline. */
    case D3DRS_LASTPIXEL:
    case D3DRS_COLORVERTEX:
    case D3DRS_LOCALVIEWER:
    case D3DRS_NORMALIZENORMALS:
    case D3DRS_DIFFUSEMATERIALSOURCE:
    case D3DRS_SPECULARMATERIALSOURCE:
    case D3DRS_AMBIENTMATERIALSOURCE:
    case D3DRS_EMISSIVEMATERIALSOURCE:
    case D3DRS_AMBIENT:
    case D3DRS_MULTISAMPLEANTIALIAS:
    case D3DRS_POINTSIZE_MIN:
    case D3DRS_POINTSIZE_MAX:
    case D3DRS_POINTSCALE_A:
    case D3DRS_POINTSCALE_B:
    case D3DRS_POINTSCALE_C:
    case D3DRS_PATCHEDGESTYLE:
    case D3DRS_PATCHSEGMENTS:
    case D3DRS_DEBUGMONITORTOKEN:
    case D3DRS_POSITIONORDER:
    case D3DRS_NORMALORDER:
        break;
    default:
        return unsupported("render state");
    }
    if (d->rs[state] != value) {
        d->rs[state] = value;
        d->state_dirty = true;
    }
    return D3D_OK;
}
static HRESULT WINAPI device_get_state(IDirect3DDevice8 *self, D3DRENDERSTATETYPE state, DWORD *out)
{
    if (!out || (unsigned)state >= STATES)
        return D3DERR_INVALIDCALL;
    *out = ((Device *)self)->rs[state];
    return D3D_OK;
}
static bool texture_op(DWORD value)
{
    return (value >= 1 && value <= 16) || (value >= 18 && value <= 21) || (value >= 24 && value <= 26);
}
static HRESULT WINAPI device_stage(IDirect3DDevice8 *self, DWORD stage, D3DTEXTURESTAGESTATETYPE state, DWORD value)
{
    Device *d = (Device *)self;
    if (stage >= STAGES || (unsigned)state >= TSTATES)
        return D3DERR_INVALIDCALL;
    switch (state) {
    case D3DTSS_COLOROP:
    case D3DTSS_ALPHAOP:
        if (!texture_op(value))
            return unsupported("texture operation");
        break;
    case D3DTSS_COLORARG0:
    case D3DTSS_COLORARG1:
    case D3DTSS_COLORARG2:
    case D3DTSS_ALPHAARG0:
    case D3DTSS_ALPHAARG1:
    case D3DTSS_ALPHAARG2:
        if ((value & D3DTA_SELECTMASK) > D3DTA_SPECULAR ||
            value & ~(D3DTA_SELECTMASK | D3DTA_COMPLEMENT | D3DTA_ALPHAREPLICATE))
            return unsupported("texture argument");
        break;
    case D3DTSS_TEXCOORDINDEX:
        if (value >= STAGES)
            return unsupported("generated texture coordinates");
        break;
    case D3DTSS_ADDRESSU:
    case D3DTSS_ADDRESSV:
    case D3DTSS_ADDRESSW:
        if (value < 1 || value > 4)
            return unsupported("texture address mode");
        break;
    case D3DTSS_MAGFILTER:
    case D3DTSS_MINFILTER:
        if (value != D3DTEXF_POINT && value != D3DTEXF_LINEAR)
            return unsupported("anisotropic texture filter");
        break;
    case D3DTSS_MIPFILTER:
        if (value > 2)
            return unsupported("mipmap filter");
        break;
    case D3DTSS_TEXTURETRANSFORMFLAGS:
        if ((value & ~(15 | D3DTTFF_PROJECTED)) || (value & 15) > 4 ||
            ((value & D3DTTFF_PROJECTED) && (value & 15) < 3))
            return D3DERR_INVALIDCALL;
        break;
    case D3DTSS_BORDERCOLOR:
    case D3DTSS_MIPMAPLODBIAS:
    case D3DTSS_MAXMIPLEVEL:
        break;
    case D3DTSS_MAXANISOTROPY:
        if (value > 1)
            return unsupported("anisotropy");
        break;
    case D3DTSS_RESULTARG:
        if (value != D3DTA_CURRENT)
            return unsupported("temporary texture register");
        break;
    default:
        return unsupported("texture stage state");
    }
    if (d->ts[stage][state] != value) {
        d->ts[stage][state] = value;
        d->state_dirty = true;
    }
    return D3D_OK;
}
static HRESULT WINAPI device_get_stage(IDirect3DDevice8 *self, DWORD stage, D3DTEXTURESTAGESTATETYPE state, DWORD *out)
{
    if (!out || stage >= STAGES || (unsigned)state >= TSTATES)
        return D3DERR_INVALIDCALL;
    *out = ((Device *)self)->ts[stage][state];
    return D3D_OK;
}
static HRESULT WINAPI device_set_texture(IDirect3DDevice8 *self, DWORD stage, IDirect3DBaseTexture8 *texture)
{
    Device *d = (Device *)self;
    Texture *t = (Texture *)texture;
    if (stage >= STAGES || (t && (t->o.kind != O_TEXTURE || t->o.device != d || t->pool == D3DPOOL_SCRATCH ||
                                  t->pool == D3DPOOL_SYSTEMMEM)))
        return D3DERR_INVALIDCALL;
    if (d->textures[stage] != t) {
        replace_object((void **)&d->textures[stage], t);
        d->state_dirty = true;
    }
    return D3D_OK;
}
static HRESULT WINAPI device_get_texture(IDirect3DDevice8 *self, DWORD stage, IDirect3DBaseTexture8 **out)
{
    if (!out || stage >= STAGES)
        return D3DERR_INVALIDCALL;
    *out = (IDirect3DBaseTexture8 *)((Device *)self)->textures[stage];
    if (*out)
        object_addref(*out);
    return D3D_OK;
}
static HRESULT WINAPI device_validate(IDirect3DDevice8 *self, DWORD *passes)
{
    Device *d = (Device *)self;
    if (!passes)
        return D3DERR_INVALIDCALL;
    for (UINT i = 0; i < STAGES; ++i) {
        if (!texture_op(d->ts[i][D3DTSS_COLOROP]) || !texture_op(d->ts[i][D3DTSS_ALPHAOP]))
            return D3DERR_UNSUPPORTEDCOLOROPERATION;
        if (d->ts[i][D3DTSS_COLOROP] == D3DTOP_DISABLE)
            break;
    }
    *passes = 1;
    return D3D_OK;
}
static HRESULT WINAPI device_get_fvf(IDirect3DDevice8 *self, DWORD *out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = ((Device *)self)->fvf;
    return D3D_OK;
}
static HRESULT WINAPI device_stream(IDirect3DDevice8 *self, UINT stream, IDirect3DVertexBuffer8 *buffer, UINT stride)
{
    Device *d = (Device *)self;
    Buffer *b = (Buffer *)buffer;
    if (stream || (b && (b->o.kind != O_VERTEX || b->o.device != d || !stride || stride > d->caps.MaxStreamStride)))
        return D3DERR_INVALIDCALL;
    replace_object((void **)&d->stream, b);
    d->stride = stride;
    return D3D_OK;
}
static HRESULT WINAPI device_get_stream(IDirect3DDevice8 *self, UINT stream, IDirect3DVertexBuffer8 **out, UINT *stride)
{
    Device *d = (Device *)self;
    if (stream || !out || !stride)
        return D3DERR_INVALIDCALL;
    *out = (IDirect3DVertexBuffer8 *)d->stream;
    *stride = d->stride;
    if (*out)
        object_addref(*out);
    return D3D_OK;
}
static HRESULT WINAPI device_indices(IDirect3DDevice8 *self, IDirect3DIndexBuffer8 *buffer, UINT base)
{
    Device *d = (Device *)self;
    Buffer *b = (Buffer *)buffer;
    if (b && (b->o.kind != O_INDEX || b->o.device != d))
        return D3DERR_INVALIDCALL;
    replace_object((void **)&d->indices, b);
    d->base_vertex = base;
    return D3D_OK;
}
static HRESULT WINAPI device_get_indices(IDirect3DDevice8 *self, IDirect3DIndexBuffer8 **out, UINT *base)
{
    Device *d = (Device *)self;
    if (!out || !base)
        return D3DERR_INVALIDCALL;
    *out = (IDirect3DIndexBuffer8 *)d->indices;
    *base = d->base_vertex;
    if (*out)
        object_addref(*out);
    return D3D_OK;
}
static bool primitive(D3DPRIMITIVETYPE type, UINT count, GLenum *mode, UINT *vertices)
{
    static const struct { GLenum mode; UINT scale, extra; } types[] = {
        [D3DPT_POINTLIST]     = {GL_POINTS, 1, 0},
        [D3DPT_LINELIST]      = {GL_LINES, 2, 0},
        [D3DPT_LINESTRIP]     = {GL_LINE_STRIP, 1, 1},
        [D3DPT_TRIANGLELIST]  = {GL_TRIANGLES, 3, 0},
        [D3DPT_TRIANGLESTRIP] = {GL_TRIANGLE_STRIP, 1, 2},
        [D3DPT_TRIANGLEFAN]   = {GL_TRIANGLE_FAN, 1, 2},
    };
    if ((unsigned)type >= SDL_arraysize(types) || !types[type].scale)
        return false;
    uint64_t n = count ? (uint64_t)count * types[type].scale + types[type].extra : 0;
    if (n > INT_MAX)
        return false;
    *mode = types[type].mode;
    *vertices = n;
    return true;
}
static HRESULT arrays(Device *d, const BYTE *data, UINT stride)
{
    if (stride < d->vertex_size)
        return D3DERR_INVALIDCALL;
    HRESULT hr = apply_state(d);
    if (FAILED(hr))
        return hr;
    /* This context uses client memory exclusively. Only pointers change
     * between batches of the same format, even for DrawPrimitiveUP. */
    for (UINT i = 0; i < SDL_arraysize(d->components); ++i) {
        if (d->bound_fvf != d->fvf) {
            if (d->components[i])
                glEnableVertexAttribArray(i);
            else {
                glDisableVertexAttribArray(i);
                float rgb = i == 1 ? 1 : 0;
                glVertexAttrib4f(i, rgb, rgb, rgb, 1);
            }
        }
        if (d->components[i]) {
            bool color = i == 1 || i == 2;
            glVertexAttribPointer(i, d->components[i], color ? GL_UNSIGNED_BYTE : GL_FLOAT,
                                  color, stride, data + d->offsets[i]);
        }
    }
    d->bound_fvf = d->fvf;
    return D3D_OK;
}
static HRESULT WINAPI device_draw(IDirect3DDevice8 *self, D3DPRIMITIVETYPE type, UINT start, UINT count)
{
    Device *d = (Device *)self;
    GLenum mode;
    UINT vertices;
    if (!d->scene || !d->stream || d->stream->locked || !d->stride || !primitive(type, count, &mode, &vertices) ||
        ((uint64_t)start + vertices) * d->stride > d->stream->size)
        return D3DERR_INVALIDCALL;
    if (!vertices)
        return D3D_OK;
    HRESULT hr = arrays(d, d->stream->data, d->stride);
    if (FAILED(hr))
        return hr;
    glDrawArrays(mode, start, vertices);
    return gl_result("DrawPrimitive");
}
/* Validate guest-owned indices before the driver reads client memory. */
static bool valid_indices(const void *data, D3DFORMAT format, UINT count, UINT min, UINT num)
{
    for (UINT i = 0; i < count; ++i) {
        UINT index = format == D3DFMT_INDEX16 ? ((const uint16_t *)data)[i] : ((const uint32_t *)data)[i];
        if (index < min || index - min >= num)
            return false;
    }
    return true;
}
static HRESULT WINAPI device_draw_indexed(IDirect3DDevice8 *self, D3DPRIMITIVETYPE type, UINT min, UINT num, UINT start,
                                          UINT count)
{
    Device *d = (Device *)self;
    GLenum mode;
    UINT vertices;
    if (!d->scene || !d->stream || !d->indices || d->stream->locked || d->indices->locked || !d->stride ||
        !primitive(type, count, &mode, &vertices))
        return D3DERR_INVALIDCALL;
    UINT indexsize = d->indices->format == D3DFMT_INDEX16 ? 2 : 4;
    if (((uint64_t)start + vertices) * indexsize > d->indices->size ||
        ((uint64_t)d->base_vertex + min + num) * d->stride > d->stream->size)
        return D3DERR_INVALIDCALL;
    if (!vertices)
        return D3D_OK;
    const BYTE *indices = d->indices->data + (size_t)start * indexsize;
    if (!valid_indices(indices, d->indices->format, vertices, min, num))
        return D3DERR_INVALIDCALL;
    HRESULT hr = arrays(d, d->stream->data + (size_t)d->base_vertex * d->stride, d->stride);
    if (FAILED(hr))
        return hr;
    glDrawElements(mode, vertices, indexsize == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, indices);
    return gl_result("DrawIndexedPrimitive");
}
static HRESULT WINAPI device_draw_up(IDirect3DDevice8 *self, D3DPRIMITIVETYPE type, UINT count, const void *data,
                                     UINT stride)
{
    Device *d = (Device *)self;
    GLenum mode;
    UINT vertices;
    if (!d->scene || !data || !primitive(type, count, &mode, &vertices))
        return D3DERR_INVALIDCALL;
    HRESULT hr = arrays(d, data, stride);
    if (FAILED(hr))
        return hr;
    if (vertices)
        glDrawArrays(mode, 0, vertices);
    replace_object((void **)&d->stream, NULL);
    d->stride = 0;
    return gl_result("DrawPrimitiveUP");
}
static HRESULT WINAPI device_draw_indexed_up(IDirect3DDevice8 *self, D3DPRIMITIVETYPE type, UINT min, UINT num,
                                             UINT count, const void *indices, D3DFORMAT format, const void *data,
                                             UINT stride)
{
    Device *d = (Device *)self;
    GLenum mode;
    UINT vertices;
    if (!d->scene || !indices || !data || (format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32) ||
        !primitive(type, count, &mode, &vertices))
        return D3DERR_INVALIDCALL;
    if (!valid_indices(indices, format, vertices, min, num))
        return D3DERR_INVALIDCALL;
    HRESULT hr = arrays(d, data, stride);
    if (FAILED(hr))
        return hr;
    if (vertices)
        glDrawElements(mode, vertices, format == D3DFMT_INDEX16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, indices);
    replace_object((void **)&d->stream, NULL);
    replace_object((void **)&d->indices, NULL);
    d->stride = 0;
    return gl_result("DrawIndexedPrimitiveUP");
}
static HRESULT WINAPI device_pixel_shader(IDirect3DDevice8 *self, DWORD handle)
{
    return handle ? unsupported("programmable pixel shader") : D3D_OK;
}
static HRESULT WINAPI device_get_pixel_shader(IDirect3DDevice8 *self, DWORD *out)
{
    if (!out)
        return D3DERR_INVALIDCALL;
    *out = 0;
    return D3D_OK;
}
static HRESULT WINAPI device_info(IDirect3DDevice8 *self, DWORD id, void *data, DWORD size) { return S_FALSE; }
static void WINAPI device_gamma(IDirect3DDevice8 *self, DWORD flags, const D3DGAMMARAMP *ramp)
{
    if (!ramp || SDL_SetWindowGammaRamp(host_window, ramp->red, ramp->green, ramp->blue))
        host_log("video: gamma ramp unsupported by window system\n");
}
static void WINAPI device_get_gamma(IDirect3DDevice8 *self, D3DGAMMARAMP *ramp)
{
    if (!ramp || SDL_GetWindowGammaRamp(host_window, ramp->red, ramp->green, ramp->blue))
        host_fail("window system cannot read gamma ramp");
}
static void WINAPI device_cursor_position(IDirect3DDevice8 *self, UINT x, UINT y, DWORD flags)
{
    if (!host_settings.windowed) {
        int w, h;
        SDL_GetWindowSize(host_window, &w, &h);
        SDL_Rect view = host_game_view(w, h);
        const DisplayMode *mode = &display_modes[host_settings.mode];
        x = view.x + x * view.w / mode->width;
        y = view.y + y * view.h / mode->height;
    }
    SDL_WarpMouseInWindow(host_window, x, y);
}
static BOOL WINAPI device_cursor_visible(IDirect3DDevice8 *self, BOOL show)
{
    return SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE) == SDL_ENABLE;
}
static void setup_vtables(void)
{
    if (vtables_ready)
        return;
    init_table(&d3d_vt, sizeof(d3d_vt));
    init_table(&device_vt, sizeof(device_vt));
    init_table(&texture_vt, sizeof(texture_vt));
    init_table(&surface_vt, sizeof(surface_vt));
    init_table(&vertex_vt, sizeof(vertex_vt));
    init_table(&index_vt, sizeof(index_vt));
#define UNKNOWN(table)                                                                                                 \
    table.QueryInterface = (void *)object_query;                                                                       \
    table.AddRef = (void *)object_addref;                                                                              \
    table.Release = (void *)object_release
#define RESOURCE(table)                                                                                                \
    UNKNOWN(table);                                                                                                    \
    table.GetDevice = (void *)resource_device;                                                                         \
    table.SetPrivateData = (void *)resource_set_private;                                                               \
    table.GetPrivateData = (void *)resource_get_private;                                                               \
    table.FreePrivateData = (void *)resource_free_private;                                                             \
    table.SetPriority = (void *)resource_priority;                                                                     \
    table.GetPriority = (void *)resource_get_priority;                                                                 \
    table.PreLoad = (void *)resource_preload;                                                                          \
    table.GetType = (void *)resource_type
    UNKNOWN(d3d_vt);
    UNKNOWN(device_vt);
    UNKNOWN(surface_vt);
    RESOURCE(texture_vt);
    RESOURCE(vertex_vt);
    RESOURCE(index_vt);
#undef RESOURCE
#undef UNKNOWN
#define D3D(method, fn) d3d_vt.method = fn
    D3D(RegisterSoftwareDevice, d3d_software);
    D3D(GetAdapterCount, d3d_count);
    D3D(GetAdapterIdentifier, d3d_identifier);
    D3D(GetAdapterModeCount, d3d_mode_count);
    D3D(EnumAdapterModes, d3d_enum_mode);
    D3D(GetAdapterDisplayMode, d3d_display);
    D3D(CheckDeviceType, d3d_check_type);
    D3D(CheckDeviceFormat, d3d_check_format);
    D3D(CheckDeviceMultiSampleType, d3d_multisample);
    D3D(CheckDepthStencilMatch, d3d_depth_match);
    D3D(GetDeviceCaps, d3d_caps);
    D3D(GetAdapterMonitor, d3d_monitor);
    D3D(CreateDevice, d3d_create);
#undef D3D
#define DEV(method, fn) device_vt.method = fn
    DEV(TestCooperativeLevel, device_cooperative);
    DEV(GetAvailableTextureMem, device_memory);
    DEV(ResourceManagerDiscardBytes, device_discard);
    DEV(GetDirect3D, device_parent);
    DEV(GetDeviceCaps, device_caps);
    DEV(GetDisplayMode, device_display);
    DEV(GetCreationParameters, device_creation);
    DEV(SetCursorPosition, device_cursor_position);
    DEV(ShowCursor, device_cursor_visible);
    DEV(Reset, device_reset);
    DEV(Present, device_present);
    DEV(GetBackBuffer, device_backbuffer);
    DEV(SetGammaRamp, device_gamma);
    DEV(GetGammaRamp, device_get_gamma);
    DEV(CreateTexture, device_texture);
    DEV(CreateVertexBuffer, device_vertex);
    DEV(CreateIndexBuffer, device_index);
    DEV(CreateImageSurface, device_image);
    DEV(CopyRects, device_copy);
    DEV(UpdateTexture, device_update);
    DEV(GetFrontBuffer, device_front);
    DEV(SetRenderTarget, device_target);
    DEV(GetRenderTarget, device_get_target);
    DEV(GetDepthStencilSurface, device_get_depth);
    DEV(BeginScene, device_begin);
    DEV(EndScene, device_end);
    DEV(Clear, device_clear);
    DEV(SetTransform, device_transform);
    DEV(GetTransform, device_get_transform);
    DEV(MultiplyTransform, device_multiply);
    DEV(SetViewport, device_viewport);
    DEV(GetViewport, device_get_viewport);
    DEV(SetRenderState, device_state);
    DEV(GetRenderState, device_get_state);
    DEV(GetTexture, device_get_texture);
    DEV(SetTexture, device_set_texture);
    DEV(GetTextureStageState, device_get_stage);
    DEV(SetTextureStageState, device_stage);
    DEV(ValidateDevice, device_validate);
    DEV(GetInfo, device_info);
    DEV(DrawPrimitive, device_draw);
    DEV(DrawIndexedPrimitive, device_draw_indexed);
    DEV(DrawPrimitiveUP, device_draw_up);
    DEV(DrawIndexedPrimitiveUP, device_draw_indexed_up);
    DEV(SetVertexShader, device_fvf);
    DEV(GetVertexShader, device_get_fvf);
    DEV(SetStreamSource, device_stream);
    DEV(GetStreamSource, device_get_stream);
    DEV(SetIndices, device_indices);
    DEV(GetIndices, device_get_indices);
    DEV(SetPixelShader, device_pixel_shader);
    DEV(GetPixelShader, device_get_pixel_shader);
#undef DEV
    texture_vt.SetLOD = texture_lod;
    texture_vt.GetLOD = texture_get_lod;
    texture_vt.GetLevelCount = texture_levels;
    texture_vt.GetLevelDesc = texture_desc;
    texture_vt.GetSurfaceLevel = texture_surface;
    texture_vt.LockRect = texture_lock;
    texture_vt.UnlockRect = texture_unlock;
    texture_vt.AddDirtyRect = texture_dirty;
    surface_vt.GetDevice = (void *)resource_device;
    surface_vt.SetPrivateData = (void *)resource_set_private;
    surface_vt.GetPrivateData = (void *)resource_get_private;
    surface_vt.FreePrivateData = (void *)resource_free_private;
    surface_vt.GetContainer = surface_container;
    surface_vt.GetDesc = surface_desc;
    surface_vt.LockRect = surface_lock;
    surface_vt.UnlockRect = surface_unlock;
    vertex_vt.Lock = (void *)buffer_lock;
    vertex_vt.Unlock = (void *)buffer_unlock;
    vertex_vt.GetDesc = vertex_desc;
    index_vt.Lock = (void *)buffer_lock;
    index_vt.Unlock = (void *)buffer_unlock;
    index_vt.GetDesc = index_desc;
    vtables_ready = true;
}
IDirect3D8 *WINAPI host_Direct3DCreate8(UINT version)
{
    /* Build 543 requests the 8.0 SDK (120); current headers describe 8.1. */
    if (version != 120 && version != D3D_SDK_VERSION) {
        host_log("video: unsupported D3D8 SDK version %u\n", version);
        return NULL;
    }
    setup_vtables();
    return new_object(sizeof(D3D), O_D3D, NULL, &d3d_vt);
}
const HostImport video_imports[] = {HOST_IMPORT(Direct3DCreate8), HOST_END};
void host_video_shutdown(void)
{
    /* Tear down devices first; their internally retained bindings are released
     * normally. Remaining guest-owned resources are then reclaimed at exit. */
    for (;;) {
        Object *o = objects;
        while (o && o->kind != O_DEVICE)
            o = o->next;
        if (!o)
            break;
        o->refs = 1;
        object_release(o);
    }
    while (objects) {
        Object *o = objects;
        if (o->kind == O_TEXTURE) {
            for (Object *s = objects; s; s = s->next)
                if (s->kind == O_SURFACE && ((Surface *)s)->texture == (Texture *)o)
                    ((Surface *)s)->texture = NULL;
        }
        o->refs = 1;
        object_release(o);
    }
}
