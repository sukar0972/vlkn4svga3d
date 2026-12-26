// Guest GLX test. Exercise both shader stages and read the rendered back buffer.
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static GLuint shader(GLenum type, const char *source)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &source, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "%s\n", log);
        exit(1);
    }
    return s;
}

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    int attrs[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                   GLX_BLUE_SIZE, 8, None};
    XVisualInfo *v = glXChooseVisual(d, DefaultScreen(d), attrs);
    if (!v) return 2;
    Window root = RootWindow(d, v->screen);
    XSetWindowAttributes a = {.colormap = XCreateColormap(d, root, v->visual, AllocNone)};
    Window w = XCreateWindow(d, root, 0, 0, 256, 256, 0, v->depth, InputOutput,
                             v->visual, CWColormap, &a);
    XMapWindow(d, w);
    XSync(d, False);
    GLXContext ctx = glXCreateContext(d, v, NULL, True);
    if (!ctx || !glXMakeCurrent(d, w, ctx)) return 3;
    printf("GL renderer: %s\n", glGetString(GL_RENDERER));
    GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER,
        "#version 120\nattribute vec2 pos; void main(){gl_Position=vec4(pos,0.,1.);}"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER,
        "#version 120\nvoid main(){gl_FragColor=vec4(1.,0.,0.,1.);}"));
    glBindAttribLocation(program, 0, "pos");
    glLinkProgram(program);
    GLint linked;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) return 4;
    glUseProgram(program);
    const GLfloat vertices[] = {-1,-1, 1,-1, 0,1};
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(0);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    static unsigned char rgb[256][256][3];
    glReadPixels(0, 0, 256, 256, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    if (glGetError() != GL_NO_ERROR) return 5;
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            int inside = abs(2*x + 1 - 256) * 2 < 512 - (2*y + 1);
            unsigned char expected[] = {inside ? 255 : 0, 0, inside ? 0 : 255};
            if (memcmp(rgb[y][x], expected, 3)) {
                fprintf(stderr, "Mismatch at %d,%d: %u %u %u\n", x, y,
                        rgb[y][x][0], rgb[y][x][1], rgb[y][x][2]);
                return 6;
            }
        }
    }
    glXSwapBuffers(d, w);
    glFinish();
    puts("TRIANGLE PASS");
    fflush(stdout);
    sleep(2);
    return 0;
}
