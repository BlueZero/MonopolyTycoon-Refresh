#include "win_gl.h"

#define WIN_GL_DEFINE(type, name) type win_gl##name;
WIN_GL_FUNCTIONS(WIN_GL_DEFINE)
#undef WIN_GL_DEFINE

bool win_gl_load(void)
{
#define WIN_GL_LOAD(type, name) \
    win_gl##name = (type)SDL_GL_GetProcAddress("gl" #name); \
    if (!win_gl##name) { \
        SDL_SetError("OpenGL entry point unavailable: gl" #name); \
        return false; \
    }
    WIN_GL_FUNCTIONS(WIN_GL_LOAD)
#undef WIN_GL_LOAD
    return true;
}
