#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <gbm.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("FAIL line %d EGL=%x GL=%x\n", __LINE__, eglGetError(), glGetError());          \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

int main(void) {
    struct gbm_device* g = gbm_create_device(open("/dev/dri/renderD128", O_RDWR));
    CHECK(g);
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, g, NULL);
    CHECK(eglInitialize(d, NULL, NULL));
    EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE}, n;
    EGLConfig cfg;
    CHECK(eglChooseConfig(d, attrs, &cfg, 1, &n) && n);
    EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ca);
    CHECK(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c));
    printf("GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s EGL=%s\n", glGetString(GL_VENDOR),
           glGetString(GL_RENDERER), glGetString(GL_VERSION), eglQueryString(d, EGL_VERSION));
    CHECK(strstr((char*)glGetString(GL_RENDERER), "virgl"));
    GLuint f, t[2];
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glGenTextures(2, t);
    glBindTexture(GL_TEXTURE_2D, t[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 7, 5, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[0], 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    unsigned char color[] = {23, 137, 199, 255};
    glBindTexture(GL_TEXTURE_2D, t[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, color);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    const char* src[] = {
        "attribute vec2 p; void main(){gl_Position=vec4(p,0.,1.);}",
        "precision mediump float; uniform sampler2D s; void main(){gl_FragColor=texture2D(s,vec2(.5));}"};
    GLuint prog = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(sh, 1, &src[i], NULL);
        glCompileShader(sh);
        glAttachShader(prog, sh);
    }
    glBindAttribLocation(prog, 0, "p");
    glLinkProgram(prog);
    glUseProgram(prog);
    float xy[] = {-1, -1, 3, -1, -1, 3};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, xy);
    glViewport(0, 0, 7, 5);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    unsigned char pixels[35][4];
    glReadPixels(0, 0, 7, 5, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    CHECK(!glGetError());
    for (int i = 0; i < 35; i++)
        CHECK(!memcmp(pixels[i], color, 4));
    puts("VIRGL_TEXTURE_PASS");
    return 0;
}
