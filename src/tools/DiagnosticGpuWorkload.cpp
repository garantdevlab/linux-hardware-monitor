#include "app/DiagnosticLoadGpuProtocol.h"

#include <charconv>
#include <csignal>
#include <cstdlib>
#include <string_view>
#include <sys/prctl.h>
#include <unistd.h>

#ifdef LHM_HAVE_EGL_HEADERS
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#endif

namespace {
using lhm::DiagnosticGpuExit;

bool argument(const char* text, unsigned& value)
{
    const std::string_view input(text);
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

#ifdef LHM_HAVE_EGL_HEADERS
using Clock = std::chrono::steady_clock;

template<class Function> Function symbol(void* library, const char* name)
{
    return reinterpret_cast<Function>(dlsym(library, name));
}

struct Egl {
    decltype(&::eglGetProcAddress) getProcAddress;
    decltype(&::eglInitialize) initialize;
    decltype(&::eglBindAPI) bindApi;
    decltype(&::eglChooseConfig) chooseConfig;
    decltype(&::eglCreateContext) createContext;
    decltype(&::eglCreatePbufferSurface) createPbuffer;
    decltype(&::eglMakeCurrent) makeCurrent;
    decltype(&::eglTerminate) terminate;

    explicit Egl(void* library)
        : getProcAddress(symbol<decltype(getProcAddress)>(library, "eglGetProcAddress")),
          initialize(symbol<decltype(initialize)>(library, "eglInitialize")),
          bindApi(symbol<decltype(bindApi)>(library, "eglBindAPI")),
          chooseConfig(symbol<decltype(chooseConfig)>(library, "eglChooseConfig")),
          createContext(symbol<decltype(createContext)>(library, "eglCreateContext")),
          createPbuffer(symbol<decltype(createPbuffer)>(library, "eglCreatePbufferSurface")),
          makeCurrent(symbol<decltype(makeCurrent)>(library, "eglMakeCurrent")),
          terminate(symbol<decltype(terminate)>(library, "eglTerminate"))
    {}

    bool available() const
    {
        return getProcAddress && initialize && bindApi && chooseConfig && createContext && createPbuffer
            && makeCurrent && terminate;
    }
};

struct Gles {
#define LHM_GL_FUNCTIONS(F) \
    F(glGetString) F(glCreateShader) F(glShaderSource) F(glCompileShader) F(glGetShaderiv) \
    F(glCreateProgram) F(glAttachShader) F(glBindAttribLocation) F(glLinkProgram) F(glGetProgramiv) \
    F(glUseProgram) F(glGetUniformLocation) F(glVertexAttribPointer) F(glEnableVertexAttribArray) \
    F(glUniform1f) F(glViewport) F(glDrawArrays) F(glReadPixels) F(glFinish) F(glGetError)
#define LHM_DECLARE_GL(name) decltype(&::name) name = nullptr;
    LHM_GL_FUNCTIONS(LHM_DECLARE_GL)
#undef LHM_DECLARE_GL

    explicit Gles(void* library)
    {
#define LHM_LOAD_GL(name) name = symbol<decltype(name)>(library, #name);
        LHM_GL_FUNCTIONS(LHM_LOAD_GL)
#undef LHM_LOAD_GL
    }

    bool available() const
    {
#define LHM_CHECK_GL(name) && name
        return true LHM_GL_FUNCTIONS(LHM_CHECK_GL);
#undef LHM_CHECK_GL
    }
#undef LHM_GL_FUNCTIONS
};

bool renderNodeMatches(const char* node, unsigned expectedMajor, unsigned expectedMinor)
{
    struct stat info{};
    return node && stat(node, &info) == 0 && S_ISCHR(info.st_mode)
        && major(info.st_rdev) == expectedMajor && minor(info.st_rdev) == expectedMinor;
}

bool softwareRenderer(std::string_view renderer)
{
    for (const auto name : {"llvmpipe", "softpipe", "swrast", "Software", "software", "SwiftShader"}) {
        if (renderer.find(name) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

GLuint compileShader(const Gles& gl, GLenum type, const char* source)
{
    const auto shader = gl.glCreateShader(type);
    gl.glShaderSource(shader, 1, &source, nullptr);
    gl.glCompileShader(shader);
    GLint compiled = 0;
    gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    return compiled ? shader : 0;
}

DiagnosticGpuExit draw(const Gles& gl, unsigned major, unsigned minor, int intensity)
{
    constexpr auto vertex = "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }";
    constexpr auto fragment = R"(
        precision highp float;
        uniform float frame;
        void main() {
            vec2 v = gl_FragCoord.xy / 1024.0 + frame * 0.0001;
            for (int i = 0; i < 128; ++i)
                v = fract(sin(v.yx * vec2(13.7, 37.1) + vec2(0.31, 0.71)) * 3.29);
            gl_FragColor = vec4(v.x, v.y, v.x * v.y, 1.0);
        }
    )";
    const auto vs = compileShader(gl, GL_VERTEX_SHADER, vertex);
    const auto fs = compileShader(gl, GL_FRAGMENT_SHADER, fragment);
    if (!vs || !fs) {
        return DiagnosticGpuExit::DrawFailed;
    }
    const auto program = gl.glCreateProgram();
    gl.glAttachShader(program, vs);
    gl.glAttachShader(program, fs);
    gl.glBindAttribLocation(program, 0, "p");
    gl.glLinkProgram(program);
    GLint linked = 0;
    gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        return DiagnosticGpuExit::DrawFailed;
    }
    gl.glUseProgram(program);
    const auto frame = gl.glGetUniformLocation(program, "frame");
    const std::array<GLfloat, 6> vertices{-1, -1, 3, -1, -1, 3};
    gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices.data());
    gl.glEnableVertexAttribArray(0);
    const auto stamp = [](Clock::time_point time) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            time.time_since_epoch()).count());
    };
    const auto render = [&](unsigned index) {
        gl.glUniform1f(frame, static_cast<GLfloat>(index));
        gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        // A pbuffer has no display refresh. One draw per finish keeps the
        // amount of submitted GPU work bounded even if the process is killed.
        gl.glFinish();
        return gl.glGetError() == GL_NO_ERROR;
    };
    gl.glViewport(0, 0, 384, 384);
    std::array<GLubyte, 4> pixel{};
    if (!render(0)) {
        return DiagnosticGpuExit::DrawFailed;
    }
    gl.glReadPixels(192, 192, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    if (gl.glGetError() != GL_NO_ERROR) {
        return DiagnosticGpuExit::DrawFailed;
    }
    std::printf("ready %u %u %lld\n", major, minor, stamp(Clock::now()));
    std::fflush(stdout);

    const auto size = lhm::radeonSceneSize(intensity);
    gl.glViewport(0, 0, size, size);
    const auto warmup = Clock::now();
    unsigned frameIndex = 1;
    do {
        if (!render(frameIndex++)) {
            return DiagnosticGpuExit::DrawFailed;
        }
    } while (Clock::now() - warmup < lhm::radeonWarmup);

    const auto steady = Clock::now();
    std::printf("steady %lld %lld\n", stamp(warmup), stamp(steady));
    std::fflush(stdout);
    unsigned completed = 0;
    do {
        if (!render(frameIndex++)) {
            return DiagnosticGpuExit::DrawFailed;
        }
        ++completed;
    } while (Clock::now() - steady < lhm::radeonMeasurement);
    std::printf("done %u %lld\n", completed, stamp(Clock::now()));
    std::fflush(stdout);
    return DiagnosticGpuExit::Success;
}

DiagnosticGpuExit runEgl(unsigned expectedMajor, unsigned expectedMinor, int intensity)
{
    auto* eglLibrary = dlopen("libEGL.so.1", RTLD_LOCAL | RTLD_NOW);
    auto* glesLibrary = dlopen("libGLESv2.so.2", RTLD_LOCAL | RTLD_NOW);
    if (!eglLibrary || !glesLibrary) {
        return DiagnosticGpuExit::RuntimeUnavailable;
    }
    const Egl egl(eglLibrary);
    const Gles gl(glesLibrary);
    if (!egl.available() || !gl.available()) {
        return DiagnosticGpuExit::RuntimeUnavailable;
    }
    const auto queryDevices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(egl.getProcAddress("eglQueryDevicesEXT"));
    const auto queryDevice = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(egl.getProcAddress("eglQueryDeviceStringEXT"));
    const auto platformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(egl.getProcAddress("eglGetPlatformDisplayEXT"));
    const auto queryDisplay = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(egl.getProcAddress("eglQueryDisplayAttribEXT"));
    if (!queryDevices || !queryDevice || !platformDisplay || !queryDisplay) {
        return DiagnosticGpuExit::RuntimeUnavailable;
    }
    std::array<EGLDeviceEXT, 32> devices{};
    EGLint deviceCount = 0;
    if (!queryDevices(static_cast<EGLint>(devices.size()), devices.data(), &deviceCount)) {
        return DiagnosticGpuExit::DeviceUnavailable;
    }
    EGLDeviceEXT target = nullptr;
    bool software = false;
    bool hardware = false;
    for (EGLint index = 0; index < deviceCount && index < static_cast<EGLint>(devices.size()); ++index) {
        const auto device = devices[static_cast<std::size_t>(index)];
        const auto extensions = queryDevice(device, EGL_EXTENSIONS);
        software |= extensions && std::string_view(extensions).find("EGL_MESA_device_software") != std::string_view::npos;
        const auto node = queryDevice(device, EGL_DRM_RENDER_NODE_FILE_EXT);
        hardware |= node != nullptr;
        if (renderNodeMatches(node, expectedMajor, expectedMinor)) {
            target = device;
            break;
        }
    }
    if (!target) {
        return software && !hardware ? DiagnosticGpuExit::SoftwareRenderer : DiagnosticGpuExit::DeviceUnavailable;
    }
    const auto display = platformDisplay(EGL_PLATFORM_DEVICE_EXT, target, nullptr);
    if (display == EGL_NO_DISPLAY || !egl.initialize(display, nullptr, nullptr) || !egl.bindApi(EGL_OPENGL_ES_API)) {
        return DiagnosticGpuExit::ContextFailed;
    }

    constexpr EGLint configAttributes[]{EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!egl.chooseConfig(display, configAttributes, &config, 1, &configs) || configs == 0) {
        return DiagnosticGpuExit::ContextFailed;
    }
    constexpr EGLint contextAttributes[]{EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const auto size = lhm::radeonSceneSize(intensity);
    const EGLint surfaceAttributes[]{EGL_WIDTH, size, EGL_HEIGHT, size, EGL_NONE};
    const auto context = egl.createContext(display, config, EGL_NO_CONTEXT, contextAttributes);
    const auto surface = egl.createPbuffer(display, config, surfaceAttributes);
    if (context == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE || !egl.makeCurrent(display, surface, surface, context)) {
        return DiagnosticGpuExit::ContextFailed;
    }

    const auto* renderer = reinterpret_cast<const char*>(gl.glGetString(GL_RENDERER));
    if (renderer && softwareRenderer(renderer)) {
        return DiagnosticGpuExit::SoftwareRenderer;
    }
    EGLAttrib bound = 0;
    if (!renderer || !queryDisplay(display, EGL_DEVICE_EXT, &bound) || !bound) {
        return DiagnosticGpuExit::RendererUnverified;
    }
    const auto actual = reinterpret_cast<EGLDeviceEXT>(bound);
    const auto* actualExtensions = queryDevice(actual, EGL_EXTENSIONS);
    if (actualExtensions && std::string_view(actualExtensions).find("EGL_MESA_device_software") != std::string_view::npos) {
        return DiagnosticGpuExit::SoftwareRenderer;
    }
    const auto* actualNode = queryDevice(actual, EGL_DRM_RENDER_NODE_FILE_EXT);
    if (!actualNode) {
        return DiagnosticGpuExit::RendererUnverified;
    }
    if (!renderNodeMatches(actualNode, expectedMajor, expectedMinor)) {
        return DiagnosticGpuExit::AdapterMismatch;
    }
    // Query the native Mesa driver as well as the EGL device. A wrapper
    // such as Zink can expose the requested device yet pick another backend.
    const auto queryDriver = reinterpret_cast<PFNEGLGETDISPLAYDRIVERNAMEPROC>(
        egl.getProcAddress("eglGetDisplayDriverName"));
    const auto* driver = queryDriver ? queryDriver(display) : nullptr;
    if (!driver || std::string_view(driver) != "radeonsi") {
        return DiagnosticGpuExit::RendererUnverified;
    }
    const auto result = draw(gl, expectedMajor, expectedMinor, intensity);
    egl.makeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    egl.terminate(display);
    return result;
}
#endif
}

int main(int argc, char** argv)
{
    unsigned major = 0, minor = 0, parent = 0, intensity = 0;
    if (argc != 5 || !argument(argv[1], major) || !argument(argv[2], minor) || !argument(argv[3], parent)
        || !argument(argv[4], intensity) || intensity < 1 || intensity > 2
        || parent == 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || static_cast<unsigned>(getppid()) != parent) {
        return static_cast<int>(DiagnosticGpuExit::InvalidRequest);
    }
    struct sigaction timeout{};
    timeout.sa_handler = [](int) { _exit(static_cast<int>(DiagnosticGpuExit::TimedOut)); };
    sigemptyset(&timeout.sa_mask);
    sigset_t alarmMask;
    sigemptyset(&alarmMask);
    sigaddset(&alarmMask, SIGALRM);
    if (sigaction(SIGALRM, &timeout, nullptr) != 0 || sigprocmask(SIG_UNBLOCK, &alarmMask, nullptr) != 0) {
        return static_cast<int>(DiagnosticGpuExit::InvalidRequest);
    }
    alarm(lhm::radeonWorkerTimeoutSeconds);
#ifdef LHM_HAVE_EGL_HEADERS
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    return static_cast<int>(runEgl(major, minor, static_cast<int>(intensity)));
#else
    return static_cast<int>(DiagnosticGpuExit::RuntimeUnavailable);
#endif
}
