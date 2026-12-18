/* OpenGL ES through unmodified Mesa (virgl) on EGL surfaceless: draws a triangle into a renderbuffer and reads one pixel back. See docs/testing.md step 13. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <string.h>

#define IMAGE_SIZE        64
#define EXPECTED_RED      51
#define EXPECTED_GREEN    153
#define EXPECTED_BLUE     255
#define COLOR_TOLERANCE   2
#define SHADER_LOG_SIZE   512
#define VERTEX_COMPONENTS 2

static const char *vertex_shader_source =
    "#version 300 es\n"
    "in vec2 position;\n"
    "void main() { gl_Position = vec4(position, 0.0, 1.0); }\n";

static const char *fragment_shader_source =
    "#version 300 es\n"
    "precision mediump float;\n"
    "out vec4 color;\n"
    "void main() { color = vec4(0.2, 0.6, 1.0, 1.0); }\n";

static const GLfloat triangle_vertices[] = { -0.8f, -0.8f, 0.8f, -0.8f, 0.0f, 0.8f };

static int fail(const char *step) {
    printf("[gles-test] FAILED: %s (EGL error 0x%x, GL error 0x%x)\n", step, eglGetError(), glGetError());
    return 1;
}

static GLuint shader_compile(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char log[SHADER_LOG_SIZE];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        printf("[gles-test] shader compile error: %s\n", log);
        return 0;
    }
    return shader;
}

static GLuint program_build(void) {
    GLuint vertex_shader = shader_compile(GL_VERTEX_SHADER, vertex_shader_source);
    GLuint fragment_shader = shader_compile(GL_FRAGMENT_SHADER, fragment_shader_source);
    if (!vertex_shader || !fragment_shader) return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex_shader);
    glAttachShader(program, fragment_shader);
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    return linked ? program : 0;
}

static int context_create(EGLDisplay *display_out) {
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint major = 0, minor = 0;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor)) return 0;
    if (!eglBindAPI(EGL_OPENGL_ES_API)) return 0;
    const EGLint context_attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, context_attributes);
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) return 0;
    *display_out = display;
    return 1;
}

static int color_matches(const GLubyte *pixel) {
    const int expected[] = { EXPECTED_RED, EXPECTED_GREEN, EXPECTED_BLUE };
    for (int channel = 0; channel < 3; channel++) {
        int difference = pixel[channel] - expected[channel];
        if (difference > COLOR_TOLERANCE || difference < -COLOR_TOLERANCE) return 0;
    }
    return 1;
}

int main(void) {
    EGLDisplay display;
    if (!context_create(&display)) return fail("EGL surfaceless context");
    printf("[gles-test] EGL %s, GL_RENDERER: %s\n", eglQueryString(display, EGL_VERSION), glGetString(GL_RENDERER));

    GLuint renderbuffer, framebuffer;
    glGenRenderbuffers(1, &renderbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, IMAGE_SIZE, IMAGE_SIZE);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffer);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return fail("framebuffer");

    GLuint program = program_build();
    if (!program) return fail("shader program");
    GLuint vertex_buffer;
    glGenBuffers(1, &vertex_buffer);
    glBindBuffer(GL_ARRAY_BUFFER, vertex_buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(triangle_vertices), triangle_vertices, GL_STATIC_DRAW);
    glVertexAttribPointer(0, VERTEX_COMPONENTS, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);

    glViewport(0, 0, IMAGE_SIZE, IMAGE_SIZE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(program);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    GLubyte center[4] = { 0 }, corner[4] = { 0 };
    glReadPixels(IMAGE_SIZE / 2, IMAGE_SIZE / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
    glReadPixels(0, IMAGE_SIZE - 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
    if (glGetError() != GL_NO_ERROR) return fail("glReadPixels");
    printf("[gles-test] center pixel %u %u %u %u, corner pixel %u %u %u %u\n",
           center[0], center[1], center[2], center[3], corner[0], corner[1], corner[2], corner[3]);
    if (!color_matches(center) || corner[0] || corner[1] || corner[2]) return fail("pixel colors");
    printf("[gles-test] triangle rendered and read back correctly\n");
    eglTerminate(display);
    return 0;
}
