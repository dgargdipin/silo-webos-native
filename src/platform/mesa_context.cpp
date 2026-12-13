#include "platform/mesa_context.hpp"

#include <cstdio>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

namespace platform {

bool MesaContext::init(int width, int height) {
    auto getPlatform = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!getPlatform) {
        std::fprintf(stderr, "mesa: eglGetPlatformDisplayEXT unavailable\n");
        return false;
    }
    EGLDisplay display = getPlatform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
        std::fprintf(stderr, "mesa: eglInitialize failed 0x%x\n", eglGetError());
        return false;
    }
    display_ = display;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfgAttrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                               EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                               EGL_NONE};
    EGLConfig config;
    EGLint count = 0;
    if (!eglChooseConfig(display, cfgAttrs, &config, 1, &count) || count < 1) {
        std::fprintf(stderr, "mesa: no GLES2 pbuffer config\n");
        return false;
    }
    const EGLint pbAttrs[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(display, config, pbAttrs);
    const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttrs);
    if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, context)) {
        std::fprintf(stderr, "mesa: surface/context/current failed 0x%x\n", eglGetError());
        return false;
    }
    surface_ = surface;
    context_ = context;
    return true;
}

std::string MesaContext::renderer() const {
    const GLubyte* value = glGetString(GL_RENDERER);
    return value ? reinterpret_cast<const char*>(value) : "";
}

MesaContext::~MesaContext() {
    if (display_ && context_) eglDestroyContext((EGLDisplay)display_, (EGLContext)context_);
    if (display_ && surface_) eglDestroySurface((EGLDisplay)display_, (EGLSurface)surface_);
    if (display_) eglTerminate((EGLDisplay)display_);
}

} // namespace platform
