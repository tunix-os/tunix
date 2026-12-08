#define GLFW_INCLUDE_ES2
#include <GLFW/glfw3.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool key_pressed, key_released;
static unsigned typed_a;
static bool resized;
static bool platform_error;
static int expected_width, expected_height;

static void report_error(int code, const char *description) {
    platform_error |= code == GLFW_PLATFORM_ERROR;
    fprintf(stderr, "GLFW error %#x: %s\n", code, description);
}

static void key(struct GLFWwindow *window, int code, int scan, int action, int mods) {
    (void)window;
    (void)scan;
    (void)mods;
    if (code == GLFW_KEY_A) {
        key_pressed |= action == GLFW_PRESS;
        key_released |= action == GLFW_RELEASE;
    }
}

static void character(struct GLFWwindow *window, unsigned codepoint) {
    (void)window;
    typed_a += codepoint == 'a';
}

static void framebuffer(struct GLFWwindow *window, int width, int height) {
    (void)window;
    resized |= width == expected_width && height == expected_height;
}

static void require(bool passed, const char *message) {
    if (!passed) {
        fprintf(stderr, "GLFW interoperability: %s\n", message);
        exit(1);
    }
}

static void present(struct GLFWwindow *window, int width, int height, float r, float g, float b) {
    glViewport(0, 0, width, height);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glfwSwapBuffers(window);
    require(glGetError() == GL_NO_ERROR, "GLES clear and swap");
}

int main(int argc, char **argv) {
    const bool managed_window = argc == 2 && !strcmp(argv[1], "--desktop");
    glfwSetErrorCallback(report_error);
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WAYLAND);
    require(glfwInit() && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND, "native Wayland platform");
    GLFWmonitor *monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode *mode = monitor ? glfwGetVideoMode(monitor) : NULL;
    require(mode && mode->width >= 640 && mode->height >= 480 && mode->refreshRate > 0 &&
             !strcmp(glfwGetMonitorName(monitor), "TUNIX-1"), "named output with a current mode");
    int x, y, width, height;
    float sx, sy;
    glfwGetMonitorPos(monitor, &x, &y);
    glfwGetMonitorContentScale(monitor, &sx, &sy);
    require(!x && !y && sx == 1 && sy == 1, "logical origin and scale");
    expected_width = mode->width;
    expected_height = mode->height;

    glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
    glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_ES_API);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    GLFWwindow *window = glfwCreateWindow(128, 96, "Tunix GLFW", NULL, NULL);
    require(window != NULL, "GLES window through EGL");
    glfwMakeContextCurrent(window);
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    require(renderer && strstr(renderer, "virgl"), "VirGL renderer");
    glfwSwapInterval(1);
    glfwGetFramebufferSize(window, &width, &height);
    require(managed_window ? width > 0 && height > 0 : width == 128 && height == 96,
            "initial framebuffer geometry");
    present(window, width, height, 0, 0, 1);

    glfwSetFramebufferSizeCallback(window, framebuffer);
    glfwSetKeyCallback(window, key);
    glfwSetCharCallback(window, character);
    glfwSetWindowMonitor(window, monitor, 0, 0, expected_width, expected_height, GLFW_DONT_CARE);
    double deadline = glfwGetTime() + 5;
    while (!resized && glfwGetTime() < deadline)
        glfwWaitEventsTimeout(0.1);
    glfwGetFramebufferSize(window, &width, &height);
    require(resized && width == expected_width && height == expected_height,
            "fullscreen configure updates the framebuffer");
    present(window, width, height, 19.f / 255, 149.f / 255, 223.f / 255);
    puts("GLFW Wayland fullscreen ready");
    fflush(stdout);
    double redraw = glfwGetTime() + 0.1;
    deadline = redraw + 10;
    while (!(key_pressed && key_released && typed_a >= 2) && glfwGetTime() < deadline) {
        glfwWaitEventsTimeout(0.1);
        if (glfwGetTime() >= redraw) {
            /* Keep presenting while the host observes this independent client. */
            present(window, width, height, 19.f / 255, 149.f / 255, 223.f / 255);
            redraw = glfwGetTime() + 0.1;
        }
    }
    require(key_pressed && key_released && typed_a >= 2, "physical key, text and repeat callbacks");
    require(!platform_error, "Wayland event and Compose initialization");

    glfwDestroyWindow(window);
    glfwTerminate();
    puts("GLFW Wayland output, EGL resize and keyboard passed");
    return 0;
}
