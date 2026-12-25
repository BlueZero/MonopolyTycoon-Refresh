#ifndef TYCOON_WIN_GL_H
#define TYCOON_WIN_GL_H

#include <stdbool.h>
#include <SDL.h>
#include <SDL_opengl.h>

/* opengl32 exports only OpenGL 1.1. Keep the driver's Win32 calling
 * convention on these shared renderer and media entry points. */
#define WIN_GL_FUNCTIONS(X) \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture) \
    X(PFNGLATTACHSHADERPROC, AttachShader) \
    X(PFNGLBINDATTRIBLOCATIONPROC, BindAttribLocation) \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer) \
    X(PFNGLBINDRENDERBUFFERPROC, BindRenderbuffer) \
    X(PFNGLBLENDEQUATIONPROC, BlendEquation) \
    X(PFNGLBLITFRAMEBUFFERPROC, BlitFramebuffer) \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus) \
    X(PFNGLCOMPILESHADERPROC, CompileShader) \
    X(PFNGLCREATEPROGRAMPROC, CreateProgram) \
    X(PFNGLCREATESHADERPROC, CreateShader) \
    X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers) \
    X(PFNGLDELETEPROGRAMPROC, DeleteProgram) \
    X(PFNGLDELETERENDERBUFFERSPROC, DeleteRenderbuffers) \
    X(PFNGLDELETESHADERPROC, DeleteShader) \
    X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, DisableVertexAttribArray) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray) \
    X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, FramebufferRenderbuffer) \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D) \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) \
    X(PFNGLGENRENDERBUFFERSPROC, GenRenderbuffers) \
    X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog) \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv) \
    X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog) \
    X(PFNGLGETSHADERIVPROC, GetShaderiv) \
    X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation) \
    X(PFNGLLINKPROGRAMPROC, LinkProgram) \
    X(PFNGLRENDERBUFFERSTORAGEPROC, RenderbufferStorage) \
    X(PFNGLSHADERSOURCEPROC, ShaderSource) \
    X(PFNGLUNIFORM1FPROC, Uniform1f) \
    X(PFNGLUNIFORM1IPROC, Uniform1i) \
    X(PFNGLUNIFORM4FPROC, Uniform4f) \
    X(PFNGLUNIFORMMATRIX4FVPROC, UniformMatrix4fv) \
    X(PFNGLUSEPROGRAMPROC, UseProgram) \
    X(PFNGLVERTEXATTRIB4FPROC, VertexAttrib4f) \
    X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer) \
    X(PFNGLWINDOWPOS2IPROC, WindowPos2i)

#define WIN_GL_DECLARE(type, name) extern type win_gl##name;
WIN_GL_FUNCTIONS(WIN_GL_DECLARE)
#undef WIN_GL_DECLARE

/* Call after making each new renderer context current, before using GL >1.1.
 * SDL_GetError describes an unavailable entry point on failure. */
bool win_gl_load(void);

#define glActiveTexture win_glActiveTexture
#define glAttachShader win_glAttachShader
#define glBindAttribLocation win_glBindAttribLocation
#define glBindFramebuffer win_glBindFramebuffer
#define glBindRenderbuffer win_glBindRenderbuffer
#define glBlendEquation win_glBlendEquation
#define glBlitFramebuffer win_glBlitFramebuffer
#define glCheckFramebufferStatus win_glCheckFramebufferStatus
#define glCompileShader win_glCompileShader
#define glCreateProgram win_glCreateProgram
#define glCreateShader win_glCreateShader
#define glDeleteFramebuffers win_glDeleteFramebuffers
#define glDeleteProgram win_glDeleteProgram
#define glDeleteRenderbuffers win_glDeleteRenderbuffers
#define glDeleteShader win_glDeleteShader
#define glDisableVertexAttribArray win_glDisableVertexAttribArray
#define glEnableVertexAttribArray win_glEnableVertexAttribArray
#define glFramebufferRenderbuffer win_glFramebufferRenderbuffer
#define glFramebufferTexture2D win_glFramebufferTexture2D
#define glGenFramebuffers win_glGenFramebuffers
#define glGenRenderbuffers win_glGenRenderbuffers
#define glGetProgramInfoLog win_glGetProgramInfoLog
#define glGetProgramiv win_glGetProgramiv
#define glGetShaderInfoLog win_glGetShaderInfoLog
#define glGetShaderiv win_glGetShaderiv
#define glGetUniformLocation win_glGetUniformLocation
#define glLinkProgram win_glLinkProgram
#define glRenderbufferStorage win_glRenderbufferStorage
#define glShaderSource win_glShaderSource
#define glUniform1f win_glUniform1f
#define glUniform1i win_glUniform1i
#define glUniform4f win_glUniform4f
#define glUniformMatrix4fv win_glUniformMatrix4fv
#define glUseProgram win_glUseProgram
#define glVertexAttrib4f win_glVertexAttrib4f
#define glVertexAttribPointer win_glVertexAttribPointer
#define glWindowPos2i win_glWindowPos2i

#endif
