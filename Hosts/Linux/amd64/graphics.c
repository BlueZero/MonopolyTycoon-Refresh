#include "bridge.h"
#define GL_GLEXT_PROTOTYPES 1
#include <SDL_opengl.h>
#include <pthread.h>
#include <stdlib.h>

/* Guest integers occupy one cdecl word; floats and doubles carry raw bits. */
static GLint i32(uint32_t bits)
{
    return (GLint)(int32_t)bits;
}

static GLfloat f32(uint32_t bits)
{
    GLfloat value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static GLdouble f64(const uint32_t *args)
{
    uint64_t bits = wide(args);
    GLdouble value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

#define GL_VOID(name, ...) \
    uint64_t gate_##name(const uint32_t *a) \
    { \
        (void)a; \
        name(__VA_ARGS__); \
        return 0; \
    }

/* Preserve the low 32 bits of signed results such as a missing uniform (-1). */
#define GL_RESULT(name, ...) \
    uint64_t gate_##name(const uint32_t *a) \
    { \
        (void)a; \
        return (uint64_t)(uint32_t)name(__VA_ARGS__); \
    }

GL_VOID(glActiveTexture, a[0])
GL_VOID(glAlphaFunc, a[0], f32(a[1]))
GL_VOID(glAttachShader, a[0], a[1])
GL_VOID(glBindAttribLocation, a[0], a[1], ptr(a[2]))
GL_VOID(glBindFramebuffer, a[0], a[1])
GL_VOID(glBindRenderbuffer, a[0], a[1])
GL_VOID(glBindTexture, a[0], a[1])
GL_VOID(glBlendEquation, a[0])
GL_VOID(glBlendFunc, a[0], a[1])
GL_VOID(glBlitFramebuffer, i32(a[0]), i32(a[1]), i32(a[2]), i32(a[3]),
        i32(a[4]), i32(a[5]), i32(a[6]), i32(a[7]), a[8], a[9])
GL_RESULT(glCheckFramebufferStatus, a[0])
GL_VOID(glClear, a[0])
GL_VOID(glClearColor, f32(a[0]), f32(a[1]), f32(a[2]), f32(a[3]))
GL_VOID(glClearDepth, f64(a))
GL_VOID(glClearStencil, i32(a[0]))
GL_VOID(glColorMask, (GLboolean)a[0], (GLboolean)a[1], (GLboolean)a[2], (GLboolean)a[3])
GL_VOID(glCompileShader, a[0])
GL_RESULT(glCreateProgram)
GL_RESULT(glCreateShader, a[0])
GL_VOID(glCullFace, a[0])
GL_VOID(glDeleteFramebuffers, i32(a[0]), ptr(a[1]))
GL_VOID(glDeleteProgram, a[0])
GL_VOID(glDeleteRenderbuffers, i32(a[0]), ptr(a[1]))
GL_VOID(glDeleteShader, a[0])
GL_VOID(glDeleteTextures, i32(a[0]), ptr(a[1]))
GL_VOID(glDepthFunc, a[0])
GL_VOID(glDepthMask, (GLboolean)a[0])
GL_VOID(glDepthRange, f64(a), f64(a + 2))
GL_VOID(glDisable, a[0])
GL_VOID(glDisableVertexAttribArray, a[0])
GL_VOID(glDrawArrays, a[0], i32(a[1]), i32(a[2]))
GL_VOID(glDrawElements, a[0], i32(a[1]), a[2], ptr(a[3]))
GL_VOID(glDrawPixels, i32(a[0]), i32(a[1]), a[2], a[3], ptr(a[4]))
GL_VOID(glEnable, a[0])
GL_VOID(glEnableVertexAttribArray, a[0])
GL_VOID(glFlush)
GL_VOID(glFramebufferRenderbuffer, a[0], a[1], a[2], a[3])
GL_VOID(glFramebufferTexture2D, a[0], a[1], a[2], a[3], i32(a[4]))
GL_VOID(glFrontFace, a[0])
GL_VOID(glGenFramebuffers, i32(a[0]), ptr(a[1]))
GL_VOID(glGenRenderbuffers, i32(a[0]), ptr(a[1]))
GL_VOID(glGenTextures, i32(a[0]), ptr(a[1]))
GL_RESULT(glGetError)
GL_VOID(glGetIntegerv, a[0], ptr(a[1]))
GL_VOID(glGetProgramInfoLog, a[0], i32(a[1]), ptr(a[2]), ptr(a[3]))
GL_VOID(glGetProgramiv, a[0], a[1], ptr(a[2]))
GL_VOID(glGetShaderInfoLog, a[0], i32(a[1]), ptr(a[2]), ptr(a[3]))
GL_VOID(glGetShaderiv, a[0], a[1], ptr(a[2]))
GL_RESULT(glGetUniformLocation, a[0], ptr(a[1]))
GL_VOID(glLinkProgram, a[0])
GL_VOID(glPixelStorei, a[0], i32(a[1]))
GL_VOID(glPixelZoom, f32(a[0]), f32(a[1]))
GL_VOID(glPolygonMode, a[0], a[1])
GL_VOID(glPopAttrib)
GL_VOID(glPushAttrib, a[0])
GL_VOID(glReadBuffer, a[0])
GL_VOID(glReadPixels, i32(a[0]), i32(a[1]), i32(a[2]), i32(a[3]), a[4], a[5], ptr(a[6]))
GL_VOID(glRenderbufferStorage, a[0], a[1], i32(a[2]), i32(a[3]))
GL_VOID(glScissor, i32(a[0]), i32(a[1]), i32(a[2]), i32(a[3]))
GL_VOID(glStencilFunc, a[0], i32(a[1]), a[2])
GL_VOID(glStencilMask, a[0])
GL_VOID(glStencilOp, a[0], a[1], a[2])
GL_VOID(glTexImage2D, a[0], i32(a[1]), i32(a[2]), i32(a[3]), i32(a[4]),
        i32(a[5]), a[6], a[7], ptr(a[8]))
GL_VOID(glTexParameterf, a[0], a[1], f32(a[2]))
GL_VOID(glTexParameterfv, a[0], a[1], ptr(a[2]))
GL_VOID(glTexParameteri, a[0], a[1], i32(a[2]))
GL_VOID(glTexSubImage2D, a[0], i32(a[1]), i32(a[2]), i32(a[3]), i32(a[4]),
        i32(a[5]), a[6], a[7], ptr(a[8]))
GL_VOID(glUniform1f, i32(a[0]), f32(a[1]))
GL_VOID(glUniform1i, i32(a[0]), i32(a[1]))
GL_VOID(glUniform4f, i32(a[0]), f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]))
GL_VOID(glUniformMatrix4fv, i32(a[0]), i32(a[1]), (GLboolean)a[2], ptr(a[3]))
GL_VOID(glUseProgram, a[0])
GL_VOID(glVertexAttrib4f, a[0], f32(a[1]), f32(a[2]), f32(a[3]), f32(a[4]))
GL_VOID(glVertexAttribPointer, a[0], i32(a[1]), a[2], (GLboolean)a[3], i32(a[4]), ptr(a[5]))
GL_VOID(glViewport, i32(a[0]), i32(a[1]), i32(a[2]), i32(a[3]))
GL_VOID(glWindowPos2i, i32(a[0]), i32(a[1]))

#undef GL_RESULT
#undef GL_VOID

uint64_t gate_glShaderSource(const uint32_t *a)
{
    GLsizei count = i32(a[1]);
    const uint32_t *guest_strings = ptr(a[2]);
    const GLint *lengths = ptr(a[3]);
    if (count <= 0 || !guest_strings) {
        glShaderSource(a[0], count, NULL, lengths);
        return 0;
    }

    /* Only the pointer vector changes width; strings and GLint lengths do not.
     * Renderer shaders use one string, requiring no heap allocation. */
    const GLchar *local[16];
    size_t n = (size_t)count;
    const GLchar **strings = n <= sizeof local / sizeof local[0] ? local : malloc(n * sizeof *strings);
    if (!strings)
        host_fail("OpenGL bridge: cannot allocate shader source pointer vector");
    for (GLsizei i = 0; i < count; ++i)
        strings[i] = ptr(guest_strings[i]);
    glShaderSource(a[0], count, strings, lengths);
    if (strings != local)
        free(strings);
    return 0;
}

/* Intern by contents rather than native address: contexts may be destroyed and
 * their driver addresses reused. Low copies remain valid for the process life. */
struct gl_string {
    struct gl_string *next;
    GLubyte text[];
};
static struct gl_string *gl_strings;
static pthread_mutex_t gl_strings_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t gate_glGetString(const uint32_t *a)
{
    const GLubyte *native = glGetString(a[0]);
    if (!native)
        return 0;

    pthread_mutex_lock(&gl_strings_lock);
    struct gl_string *entry;
    for (entry = gl_strings; entry; entry = entry->next)
        if (!strcmp((const char *)entry->text, (const char *)native))
            break;
    if (!entry) {
        size_t bytes = strlen((const char *)native) + 1;
        entry = low_alloc(sizeof *entry + bytes);
        if (!entry)
            host_fail("OpenGL bridge: cannot allocate low string copy");
        memcpy(entry->text, native, bytes);
        entry->next = gl_strings;
        gl_strings = entry;
    }
    uint32_t result = word(entry->text);
    pthread_mutex_unlock(&gl_strings_lock);
    return (uint64_t)result;
}
