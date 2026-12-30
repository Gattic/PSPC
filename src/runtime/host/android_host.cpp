// SPDX-License-Identifier: GPL-2.0-or-later
//
// Android host: EGL/GLES2 presentation on a SurfaceView, AAudio output, and input state from the
// Java UI. The emulation thread calls PresentFrame; a dedicated render thread owns the EGL
// surface and swaps frames as the display refreshes.
#include "runtime/host/host.h"
#include "runtime/host/android_host.h"

#include <aaudio/AAudio.h>
#include <errno.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "common/log.h"

namespace host {
namespace {

std::atomic<bool> g_headless{true};
Config g_cfg;
std::atomic<int> g_fitScale{1};
std::atomic<u32> g_buttons{0};
std::atomic<int> g_lx{128}, g_ly{128};
std::atomic<int> g_volume{100};

std::mutex g_quitMutex;
std::function<void()> g_onQuit;
std::mutex g_frameMutex;
std::vector<u32> g_frame;
std::vector<u32> g_renderFrame;
int g_frameW = 0, g_frameH = 0;
std::atomic<bool> g_frameDirty{false};
std::atomic<bool> g_screenshotRequested{false};

struct RenderSync {
	std::mutex mutex;
	std::condition_variable cv;
	ANativeWindow *pending = nullptr;
	bool hasPending = false;
	u64 requestEpoch = 0, seenEpoch = 0, doneEpoch = 0;
	bool running = false;
	bool stop = false;
};
RenderSync g_render;

void SignalRender() { g_render.cv.notify_all(); }

// ---------------------------------------------------------------- audio ring

constexpr u32 kRingFrames = 16384;  // ~370 ms, far above the 100 ms pacing mark
constexpr u32 kMaxQueuedFrames = 44100 / 10;
s16 *g_ring = nullptr;
std::atomic<u32> g_ringRead{0}, g_ringWrite{0};
AAudioStream *g_audio = nullptr;
std::atomic<bool> g_audioRunning{false};
std::atomic<u64> g_audioFramesConsumed{0};

aaudio_data_callback_result_t AudioCallback(AAudioStream *, void *, void *audioData, int32_t numFrames) {
	s16 *out = (s16 *)audioData;
	if (!g_ring || numFrames <= 0) {
		if (out && numFrames > 0) memset(out, 0, (size_t)numFrames * 4);
		return AAUDIO_CALLBACK_RESULT_CONTINUE;
	}
	const u32 read = g_ringRead.load(std::memory_order_relaxed);
	const u32 write = g_ringWrite.load(std::memory_order_acquire);
	const u32 available = write - read;
	const u32 take = std::min<u32>((u32)numFrames, available);
	u32 done = 0;
	while (done < take) {
		const u32 pos = (read + done) % kRingFrames;
		const u32 chunk = std::min<u32>(take - done, kRingFrames - pos);
		memcpy(out + (size_t)done * 2, g_ring + (size_t)pos * 2, (size_t)chunk * 4);
		done += chunk;
	}
	if (take < (u32)numFrames) memset(out + (size_t)take * 2, 0, (size_t)((u32)numFrames - take) * 4);
	g_ringRead.store(read + take, std::memory_order_release);
	g_audioFramesConsumed.fetch_add(take, std::memory_order_relaxed);
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void OpenAudio() {
	AAudioStreamBuilder *builder = nullptr;
	if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) return;
	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
	AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setChannelCount(builder, 2);
	AAudioStreamBuilder_setSampleRate(builder, 44100);
	AAudioStreamBuilder_setDataCallback(builder, AudioCallback, nullptr);
	AAudioStream *stream = nullptr;
	const aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &stream);
	AAudioStreamBuilder_delete(builder);
	if (result != AAUDIO_OK || !stream) {
		LOGW("HOST", "AAudio stream unavailable (%d); audio disabled", (int)result);
		return;
	}
	g_ring = new s16[(size_t)kRingFrames * 2]();
	g_ringRead.store(0);
	g_ringWrite.store(0);
	g_audioFramesConsumed.store(0);
	g_audio = stream;
	AAudioStream_requestStart(stream);
	g_audioRunning.store(true);
	LOGI("HOST", "AAudio stream started: %d Hz, %d channels", AAudioStream_getSampleRate(stream),
	     AAudioStream_getChannelCount(stream));
}

void CloseAudio() {
	g_audioRunning.store(false);
	if (g_audio) {
		AAudioStream_requestStop(g_audio);
		AAudioStream_close(g_audio);
		g_audio = nullptr;
	}
	delete[] g_ring;
	g_ring = nullptr;
	LOGI("HOST", "AAudio stream stopped: %llu stereo frames consumed",
	     (unsigned long long)g_audioFramesConsumed.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------- EGL renderer

GLuint Compile(GLenum type, const char *source) {
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512] = {};
		glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
		LOGW("HOST", "EGL shader compile failed: %s", log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

struct GlState {
	EGLDisplay display = EGL_NO_DISPLAY;
	EGLContext context = EGL_NO_CONTEXT;
	EGLSurface surface = EGL_NO_SURFACE;
	EGLConfig config = nullptr;
	ANativeWindow *window = nullptr;
	GLuint program = 0, texture = 0;
	int width = 0, height = 0;

	bool InitDisplay() {
		if (display != EGL_NO_DISPLAY) return true;
		display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
		if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
			display = EGL_NO_DISPLAY;
			return false;
		}
		eglBindAPI(EGL_OPENGL_ES_API);
		const EGLint attribs[] = {
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
			EGL_NONE,
		};
		EGLint count = 0;
		if (!eglChooseConfig(display, attribs, &config, 1, &count) || count < 1) {
			LOGW("HOST", "No EGL window config");
			return false;
		}
		const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
		context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttribs);
		if (context == EGL_NO_CONTEXT) {
			LOGW("HOST", "eglCreateContext failed");
			return false;
		}
		return true;
	}

	bool InitGl() {
		if (program) return true;
		static const char *kVertex =
			"attribute vec2 aPos; attribute vec2 aTex; varying vec2 vTex;\n"
			"void main() { gl_Position = vec4(aPos, 0.0, 1.0); vTex = aTex; }\n";
		static const char *kFragment =
			"precision mediump float; varying vec2 vTex; uniform sampler2D uTex;\n"
			"void main() { gl_FragColor = texture2D(uTex, vTex); }\n";
		GLuint vs = Compile(GL_VERTEX_SHADER, kVertex);
		GLuint fs = Compile(GL_FRAGMENT_SHADER, kFragment);
		if (!vs || !fs) return false;
		program = glCreateProgram();
		glAttachShader(program, vs);
		glAttachShader(program, fs);
		glBindAttribLocation(program, 0, "aPos");
		glBindAttribLocation(program, 1, "aTex");
		glLinkProgram(program);
		glDeleteShader(vs);
		glDeleteShader(fs);
		GLint linked = 0;
		glGetProgramiv(program, GL_LINK_STATUS, &linked);
		if (!linked) {
			LOGW("HOST", "EGL program link failed");
			glDeleteProgram(program);
			program = 0;
			return false;
		}
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		return true;
	}

	bool Attach(ANativeWindow *next) {
		if (!InitDisplay()) {
			ANativeWindow_release(next);
			return false;
		}
		surface = eglCreateWindowSurface(display, config, next, nullptr);
		if (surface == EGL_NO_SURFACE) {
			LOGW("HOST", "eglCreateWindowSurface failed: %08x", eglGetError());
			ANativeWindow_release(next);
			return false;
		}
		if (!eglMakeCurrent(display, surface, surface, context)) {
			LOGW("HOST", "eglMakeCurrent failed: %08x", eglGetError());
			eglDestroySurface(display, surface);
			surface = EGL_NO_SURFACE;
			ANativeWindow_release(next);
			return false;
		}
		window = next;
		width = ANativeWindow_getWidth(next);
		height = ANativeWindow_getHeight(next);
		if (!InitGl()) return false;
		LOGI("HOST", "EGL surface attached: %dx%d", width, height);
		return true;
	}

	void Detach() {
		if (surface != EGL_NO_SURFACE) {
			eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			eglDestroySurface(display, surface);
			surface = EGL_NO_SURFACE;
		}
		if (window) {
			ANativeWindow_release(window);
			window = nullptr;
		}
	}

	void Destroy() {
		Detach();
		if (display != EGL_NO_DISPLAY) {
			if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
			eglTerminate(display);
			eglReleaseThread();
		}
		display = EGL_NO_DISPLAY;
		context = EGL_NO_CONTEXT;
	}
};

void SaveScreenshot(int width, int height) {
	if (width <= 0 || height <= 0) return;
	std::vector<u8> rgba((size_t)width * (size_t)height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
	const GLenum glError = glGetError();
	size_t glNonZero = 0;
	for (u8 v : rgba) glNonZero += v != 0;
	size_t srcNonZero = 0;
	for (u8 v : g_renderFrame) srcNonZero += v != 0;
	LOGI("HOST", "Screenshot probe: gl=%dx%d nonzero=%zu/%zu err=0x%x source=%dx%d nonzero=%zu/%zu",
	     width, height, glNonZero, rgba.size(), (unsigned)glError, g_frameW, g_frameH, srcNonZero, g_renderFrame.size());
	std::filesystem::path dir = g_cfg.screenshotDir.empty() ? "/data/local/tmp" : g_cfg.screenshotDir;
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	const time_t now = time(nullptr);
	tm local{};
	localtime_r(&now, &local);
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &local);
	const std::string base = std::string(g_cfg.gameName.empty() ? "pspc" : g_cfg.gameName) + "_" + stamp;
	std::filesystem::path file = dir / (base + ".bmp");
	for (int n = 2; std::filesystem::exists(file, ec); n++) file = dir / (base + "_" + std::to_string(n) + ".bmp");
	const int rowBytes = (width * 3 + 3) & ~3;
	std::vector<u8> bmp(54 + (size_t)rowBytes * (size_t)height, 0);
	bmp[0] = 'B';
	bmp[1] = 'M';
	auto put32 = [&](size_t at, u32 v) { memcpy(&bmp[at], &v, 4); };
	put32(2, (u32)bmp.size());
	put32(10, 54);
	put32(14, 40);
	put32(18, (u32)width);
	put32(22, (u32)height);
	bmp[26] = 1;
	bmp[28] = 24;
	put32(34, (u32)(rowBytes * height));
	for (int y = 0; y < height; y++) {
		u8 *row = &bmp[54 + (size_t)y * (size_t)rowBytes];
		const u8 *src = &rgba[(size_t)y * (size_t)width * 4];
		for (int x = 0; x < width; x++) {
			row[x * 3 + 0] = src[x * 4 + 2];
			row[x * 3 + 1] = src[x * 4 + 1];
			row[x * 3 + 2] = src[x * 4 + 0];
		}
	}
	FILE *f = fopen(file.c_str(), "wb");
	if (f) {
		fwrite(bmp.data(), 1, bmp.size(), f);
		fclose(f);
		LOGI("HOST", "Screenshot saved to %s", file.c_str());
	} else {
		LOGW("HOST", "Cannot write screenshot %s", file.c_str());
	}
}

void RendererThread() {
	GlState g;
	for (;;) {
		ANativeWindow *next = nullptr;
		u64 epoch = 0;
		bool change = false, stop = false;
		{
			std::unique_lock<std::mutex> lock(g_render.mutex);
			g_render.running = true;
			g_render.cv.wait_for(lock, std::chrono::milliseconds(8), [] {
				return g_render.stop || g_render.seenEpoch != g_render.requestEpoch || g_frameDirty.load();
			});
			stop = g_render.stop;
			if (g_render.seenEpoch != g_render.requestEpoch) {
				change = true;
				epoch = g_render.requestEpoch;
				if (g_render.hasPending) {
					next = g_render.pending;
					g_render.pending = nullptr;
					g_render.hasPending = false;
				}
			}
		}
		if (change) {
			g.Detach();
			if (next) g.Attach(next);
			{
				std::lock_guard<std::mutex> lock(g_render.mutex);
				g_render.seenEpoch = epoch;
				g_render.doneEpoch = epoch;
			}
			g_render.cv.notify_all();
		}
		if (stop) break;
		if (g.surface == EGL_NO_SURFACE) continue;
		bool haveFrame = false;
		int fw = 0, fh = 0;
		{
			std::lock_guard<std::mutex> lock(g_frameMutex);
			if (g_frameDirty.load() && !g_frame.empty()) {
				std::swap(g_frame, g_renderFrame);
				g_frameDirty.store(false);
				fw = g_frameW;
				fh = g_frameH;
				haveFrame = true;
			}
		}
		if (!haveFrame) continue;
		if (!g.program || !g.texture) continue;
		// Surface size can change when the window is resized or rotated; query the current buffer.
		const int width = ANativeWindow_getWidth(g.window), height = ANativeWindow_getHeight(g.window);
		if (width <= 0 || height <= 0) continue;
		glBindTexture(GL_TEXTURE_2D, g.texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, fw, fh, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_renderFrame.data());
		glClearColor(0.f, 0.f, 0.f, 1.f);
		glViewport(0, 0, width, height);
		glClear(GL_COLOR_BUFFER_BIT);
		const float pictureAspect = 480.0f / 272.0f;
		int vw = width, vh = height;
		if ((float)width / (float)height > pictureAspect) vw = (int)((float)height * pictureAspect + 0.5f);
		else vh = (int)((float)width / pictureAspect + 0.5f);
		glViewport((width - vw) / 2, (height - vh) / 2, vw, vh);
		static const GLfloat verts[] = {
			-1.f, 1.f, 0.f, 0.f,
			-1.f, -1.f, 0.f, 1.f,
			1.f, 1.f, 1.f, 0.f,
			1.f, -1.f, 1.f, 1.f,
		};
		glUseProgram(g.program);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, g.texture);
		glUniform1i(glGetUniformLocation(g.program, "uTex"), 0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, verts);
		glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, verts + 2);
		glEnableVertexAttribArray(0);
		glEnableVertexAttribArray(1);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		if (g_screenshotRequested.exchange(false)) SaveScreenshot(width, height);
		eglSwapBuffers(g.display, g.surface);
	}
	g.Destroy();
	{
		std::lock_guard<std::mutex> lock(g_render.mutex);
		g_render.running = false;
		g_render.doneEpoch = g_render.requestEpoch;
	}
	g_render.cv.notify_all();
}

}  // namespace

bool IsHeadless() { return g_headless.load(); }

int Run(const Config &cfg, const std::function<int()> &emulation, const std::function<void()> &onQuit) {
	g_headless = cfg.headless;
	g_cfg = cfg;
	g_volume = std::clamp(cfg.volume, 0, 100);
	{
		std::lock_guard<std::mutex> lock(g_quitMutex);
		g_onQuit = onQuit;
	}
	if (cfg.headless) {
		int r = emulation();
		std::lock_guard<std::mutex> lock(g_quitMutex);
		g_onQuit = nullptr;
		return r;
	}
	{
		std::lock_guard<std::mutex> lock(g_render.mutex);
		g_render.stop = false;
	}
	OpenAudio();
	std::thread renderer(RendererThread);
	int result = emulation();
	{
		std::lock_guard<std::mutex> lock(g_render.mutex);
		g_render.stop = true;
	}
	g_render.cv.notify_all();
	renderer.join();
	CloseAudio();
	{
		std::lock_guard<std::mutex> lock(g_render.mutex);
		if (g_render.pending) ANativeWindow_release(g_render.pending);
		g_render.pending = nullptr;
		g_render.hasPending = false;
	}
	std::lock_guard<std::mutex> lock(g_quitMutex);
	g_onQuit = nullptr;
	return result;
}

SdlInfo GetSdlInfo() { return {"", "android-egl", "aaudio"}; }

void RequestQuit() {
	std::function<void()> fn;
	{
		std::lock_guard<std::mutex> lock(g_quitMutex);
		fn = g_onQuit;
	}
	if (fn) fn();
}

void SetVolume(int volume) { g_volume = std::clamp(volume, 0, 100); }

void PresentFrame(const u32 *rgba, int width, int height, int stride) {
	if (g_headless.load()) return;
	if (!rgba || width <= 0 || height <= 0) return;
	{
		std::lock_guard<std::mutex> lock(g_frameMutex);
		g_frame.resize((size_t)width * (size_t)height);
		for (int y = 0; y < height; ++y)
			memcpy(&g_frame[(size_t)y * width], rgba + (size_t)y * stride, (size_t)width * 4);
		g_frameW = width;
		g_frameH = height;
		g_frameDirty.store(true);
	}
	SignalRender();
}

void *NativeWindow() { return nullptr; }
int FitScale() { return g_fitScale.load(); }
void SetFramePresenter(std::function<bool(const u32 *, int, int, int)> presenter) { (void)presenter; }
bool ScreenshotRequested() { return false; }
void SaveScreenshotIfRequested(const u32 *, int, int) {}

CtrlState GetCtrl() {
	CtrlState s;
	s.buttons = g_buttons.load();
	s.lx = (u8)g_lx.load();
	s.ly = (u8)g_ly.load();
	return s;
}

bool AudioSubmit(const s16 *samples, int frames, bool waitForSpace) {
	if (g_headless.load() || !g_audioRunning.load() || !g_ring || !samples || frames <= 0) return false;
	u32 write = g_ringWrite.load(std::memory_order_relaxed);
	for (;;) {
		const u32 read = g_ringRead.load(std::memory_order_acquire);
		const u32 used = write - read;
		if (used <= kMaxQueuedFrames) break;
		if (!waitForSpace) return false;
		usleep(1000);
	}
	const u32 read = g_ringRead.load(std::memory_order_acquire);
	const u32 used = write - read;
	if (used + (u32)frames > kRingFrames) return false;
	int volume = g_volume.load();
	const int n = frames;
	if (volume >= 100) {
		u32 done = 0;
		while (done < (u32)n) {
			const u32 pos = (write + done) % kRingFrames;
			const u32 chunk = std::min<u32>((u32)n - done, kRingFrames - pos);
			memcpy(g_ring + (size_t)pos * 2, samples + (size_t)done * 2, (size_t)chunk * 4);
			done += chunk;
		}
	} else {
		std::vector<s16> scaled((size_t)n * 2);
		for (size_t i = 0; i < scaled.size(); ++i) scaled[i] = (s16)(samples[i] * volume / 100);
		u32 done = 0;
		while (done < (u32)n) {
			const u32 pos = (write + done) % kRingFrames;
			const u32 chunk = std::min<u32>((u32)n - done, kRingFrames - pos);
			memcpy(g_ring + (size_t)pos * 2, scaled.data() + (size_t)done * 2, (size_t)chunk * 4);
			done += chunk;
		}
	}
	g_ringWrite.store(write + (u32)n, std::memory_order_release);
	return true;
}

int AudioQueuedFrames() {
	if (!g_audioRunning.load() || !g_ring) return 0;
	return (int)(g_ringWrite.load(std::memory_order_acquire) - g_ringRead.load(std::memory_order_acquire));
}

}  // namespace host

namespace androidhost {

void SetWindow(ANativeWindow *window) {
	if (!window) {
		// Detach synchronously: surfaceDestroyed must not return while EGL still uses the window.
		std::unique_lock<std::mutex> lock(host::g_render.mutex);
		if (host::g_render.hasPending && host::g_render.pending) {
			ANativeWindow_release(host::g_render.pending);
			host::g_render.pending = nullptr;
			host::g_render.hasPending = false;
		}
		host::g_render.requestEpoch++;
		const u64 target = host::g_render.requestEpoch;
		host::g_render.cv.notify_all();
		host::g_render.cv.wait_for(lock, std::chrono::milliseconds(1000), [&] { return !host::g_render.running || host::g_render.doneEpoch == target; });
		return;
	}
	{
		std::unique_lock<std::mutex> lock(host::g_render.mutex);
		if (host::g_render.hasPending && host::g_render.pending) ANativeWindow_release(host::g_render.pending);
		host::g_render.pending = window;
		host::g_render.hasPending = true;
		host::g_render.requestEpoch++;
		const u64 target = host::g_render.requestEpoch;
		if (!host::g_render.running) return;
		host::g_render.cv.notify_all();
		host::g_render.cv.wait_for(lock, std::chrono::milliseconds(1000), [&] { return !host::g_render.running || host::g_render.doneEpoch == target; });
	}
}

void SetInput(u32 buttons, int lx, int ly) {
	host::g_lx.store(std::clamp(lx, 0, 255));
	host::g_ly.store(std::clamp(ly, 0, 255));
	if (host::g_buttons.exchange(buttons) != buttons)
		LOGI("ANDROID", "Input buttons=0x%04x lx=%d ly=%d", buttons, lx, ly);
}

void SetVolumeLive(int volume) { host::g_volume.store(std::clamp(volume, 0, 100)); }

void RequestScreenshot() { host::g_screenshotRequested.store(true); }

}  // namespace androidhost
