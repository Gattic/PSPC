// SPDX-License-Identifier: GPL-2.0-or-later
// OpenGL ES 3.1 hardware GE renderer for Android. Like the desktop OpenGL
// backend it keeps the GE's integer framebuffer and depth formats in R32UI
// textures and runs the shared D3D11-derived pixel shader on the GPU. Android's
// GLES 3.1 has no ordered-fragment-interlock extension on most devices, so this
// backend draws one primitive at a time with a memory barrier between them.
#include "gpu/hw/gles_backend.h"
#include "common/log.h"
#include "gpu/color.h"
#include "gpu/gemath.h"
#include "gpu/hw/draw_data.h"
#include "gles_shaders.h"
#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace gpu::hw {
namespace {

const char kVertex[] = R"GLSL(#version 310 es
precision highp float;
precision highp int;
layout(location=0) in vec2 position;
layout(location=1) in vec2 inZF;
layout(location=2) in uvec4 inC0;
layout(location=3) in uvec4 inC1;
layout(location=4) in vec3 inSTQ;
layout(location=5) in uint inState;
layout(location=6) in float inLOD;
uniform vec2 extent;
out vec4 color0;
out vec3 color1;
out vec3 stq;
out vec2 zf;
flat out uint state;
flat out float lod;
void main() {
 gl_Position=vec4(position*2.0/extent-1.0,0,1);
 color0=vec4(inC0); color1=vec3(inC1.rgb); stq=inSTQ; zf=inZF; state=inState; lod=inLOD;
})GLSL";

// Surface texture -> mapped SSBO for write-back to guest memory. GLES 3.1 has
// no glGetTextureImage, so this compute shader is the readback path.
const char kDownload[] = R"GLSL(#version 310 es
layout(local_size_x=8, local_size_y=8) in;
precision highp float;
precision highp int;
layout(binding=0) uniform highp usampler2D srcTex;
layout(std430, binding=0) writeonly buffer Out { uint data[]; };
uniform ivec2 size;
void main() {
 ivec2 p=ivec2(gl_GlobalInvocationID.xy);
 if (p.x>=size.x || p.y>=size.y) return;
 data[p.y*size.x+p.x]=texelFetch(srcTex, p, 0).r;
}
)GLSL";

GLuint CompileShader(GLenum kind, const std::string &text) {
	GLuint shader = glCreateShader(kind);
	const char *p = text.c_str();
	glShaderSource(shader, 1, &p, nullptr);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		GLint n = 0;
		glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &n);
		std::string error((size_t)std::max(n, 1), '\0');
		glGetShaderInfoLog(shader, n, nullptr, error.data());
		glDeleteShader(shader);
		throw std::runtime_error(error);
	}
	return shader;
}

GLuint LinkProgram(const std::string &first, const std::string &second = {}) {
	GLuint a = CompileShader(second.empty() ? GL_COMPUTE_SHADER : GL_VERTEX_SHADER, first), b = 0;
	try {
		if (!second.empty())
			b = CompileShader(GL_FRAGMENT_SHADER, second);
	} catch (...) {
		glDeleteShader(a);
		if (b)
			glDeleteShader(b);
		throw;
	}
	GLuint p = glCreateProgram();
	glAttachShader(p, a);
	if (b)
		glAttachShader(p, b);
	glLinkProgram(p);
	glDeleteShader(a);
	if (b)
		glDeleteShader(b);
	GLint ok = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		GLint n = 0;
		glGetProgramiv(p, GL_INFO_LOG_LENGTH, &n);
		std::string error((size_t)std::max(n, 1), '\0');
		glGetProgramInfoLog(p, n, nullptr, error.data());
		glDeleteProgram(p);
		throw std::runtime_error(error);
	}
	return p;
}

GLuint MakeTexture(int w, int h, GLenum format = GL_R32UI) {
	GLuint t = 0;
	glGenTextures(1, &t);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	if (glGetError() != GL_NO_ERROR) {
		glDeleteTextures(1, &t);
		throw std::runtime_error("GLES texture allocation failed");
	}
	return t;
}

void UploadRaw(GLuint texture, int w, int h, const u32 *data) {
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED_INTEGER, GL_UNSIGNED_INT, data);
	glBindTexture(GL_TEXTURE_2D, 0);
}

void UploadRGBA8(GLuint texture, int w, int h, const u32 *data) {
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, texture);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, data);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glBindTexture(GL_TEXTURE_2D, 0);
}

void SetUInt(GLuint p, GLint loc, unsigned v) {
	if (loc >= 0)
		glProgramUniform1ui(p, loc, v);
}
void SetInt(GLuint p, GLint loc, int v) {
	if (loc >= 0)
		glProgramUniform1i(p, loc, v);
}
void SetIVec(GLuint p, GLint loc, int x, int y) {
	if (loc >= 0)
		glProgramUniform2i(p, loc, x, y);
}
void SetFVec(GLuint p, GLint loc, float x, float y) {
	if (loc >= 0)
		glProgramUniform2f(p, loc, x, y);
}
void Barrier() { glMemoryBarrier(GL_ALL_BARRIER_BITS); }
void ImageBarrier() { glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT); }

struct Surface {
	u32 addr = 0;
	int stride = 0, fmt = 0, h = 0;
	GLuint texture = 0;
	bool dirty = false;
	std::vector<u32> shadow;
};

class GLESBackend final : public RenderBackend, private DrawData {
	std::string glVendor_, glRenderer_, glVersion_, glDriver_;
	EGLDisplay display_ = EGL_NO_DISPLAY;
	EGLContext context_ = EGL_NO_CONTEXT;
	EGLSurface surface_ = EGL_NO_SURFACE;
	bool initialized_ = false;
	std::recursive_mutex mutex_;
	GLuint dummyDepth_ = 0, dummyTex_ = 0;
	GLuint vao_ = 0, vb_ = 0, sb_ = 0, downloadBuf_ = 0, fbo_ = 0, rb_ = 0;
	int rbW_ = 0, rbH_ = 0;
	GLuint programs_[16] = {}, download_ = 0;
	GLint extentLoc_[16] = {}, scaleLoc_[16] = {}, texLoc_[16] = {}, rttLoc_[16] = {};
	GLint downloadSizeLoc_ = -1, downloadTexLoc_ = -1;
	GLint maxTextureSide_ = 1024;
	GLint maxViewport_[2] = { 1024, 1024 };
	bool printStats_ = false;
	u64 syncs_ = 0, batches_ = 0, prims_ = 0, downloads_ = 0;
	bool firstLogged_ = false;
	std::vector<std::unique_ptr<Surface>> surfaces_;
	struct DecodedTexture {
		GLuint texture;
		int w, h, wrap, maxLevel;
		u64 hash;
		std::array<u32, 8> levels;
		std::vector<u32> pixels;
		size_t Bytes() const { return pixels.size() * sizeof(u32) * 2; }
	};
	static constexpr size_t MAX_DECODED_TEXTURES = 32, MAX_DECODED_BYTES = 64 * 1024 * 1024;
	std::vector<DecodedTexture> decodedTextures_;
	size_t decodedBytes_ = 0;

	struct Current {
		std::unique_lock<std::recursive_mutex> lock;
		EGLDisplay display;
		EGLContext previous;
		EGLSurface previousDraw, previousRead;
		bool changed = false;
		explicit Current(GLESBackend &b) : lock(b.mutex_), display(b.display_) {
			previous = eglGetCurrentContext();
			previousDraw = eglGetCurrentSurface(EGL_DRAW);
			previousRead = eglGetCurrentSurface(EGL_READ);
			if (previous != b.context_) {
				if (!eglMakeCurrent(b.display_, b.surface_, b.surface_, b.context_))
					throw std::runtime_error("eglMakeCurrent failed");
				changed = true;
			}
		}
		~Current() {
			if (!changed)
				return;
			if (previous == EGL_NO_CONTEXT)
				eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			else
				eglMakeCurrent(display, previousDraw, previousRead, previous);
		}
	};

	u32 Read(const Surface &s, int x, int y) {
		int bpp = s.fmt == 3 ? 4 : 2;
		u32 off = (s.addr - VRAM_BASE + (u32)(y * s.stride + x) * bpp) & (VRAM_SIZE - 1), v = 0;
		memcpy(&v, VramPtr() + off, bpp);
		return v;
	}

	void Validate(Surface &s) {
		if (s.dirty)
			return;
		std::vector<u32> native((size_t)s.stride * s.h);
		bool changed = false;
		for (int y = 0; y < s.h; ++y)
			for (int x = 0; x < s.stride; ++x) {
				const size_t i = (size_t)y * s.stride + x;
				const u32 value = Read(s, x, y);
				native[i] = value;
				if (value != s.shadow[i])
					changed = true;
			}
		if (!changed)
			return;
		UploadRaw(s.texture, s.stride, s.h, native.data());
		s.shadow = std::move(native);
		Barrier();
	}

	Surface *Find(u32 addr, int stride, int fmt) {
		addr = FoldAddress(addr);
		for (auto &s : surfaces_)
			if (s->addr == addr && s->stride == stride && s->fmt == fmt)
				return s.get();
		return nullptr;
	}

	Surface *Get(u32 addr, int stride, int fmt, int height) {
		Surface *s = Find(addr, stride, fmt);
		if (s) {
			auto it = std::find_if(surfaces_.begin(), surfaces_.end(), [s](const auto &item) { return item.get() == s; });
			std::rotate(it, it + 1, surfaces_.end());
		}
		if (!s) {
			if (surfaces_.size() >= 4) {
				if (surfaces_.front()->dirty)
					Download(*surfaces_.front());
				glDeleteTextures(1, &surfaces_.front()->texture);
				surfaces_.erase(surfaces_.begin());
			}
			auto item = std::make_unique<Surface>();
			item->addr = FoldAddress(addr);
			item->stride = stride;
			item->fmt = fmt;
			s = item.get();
			surfaces_.push_back(std::move(item));
		}
		if (!s->texture || s->h < height) {
			if (s->texture && s->dirty)
				Download(*s);
			GLuint replacement = MakeTexture(stride, height);
			std::vector<u32> native((size_t)stride * height);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < stride; ++x)
					native[(size_t)y * stride + x] = Read(*s, x, y);
			UploadRaw(replacement, stride, height, native.data());
			if (s->texture)
				glDeleteTextures(1, &s->texture);
			s->texture = replacement;
			s->shadow = std::move(native);
			s->h = height;
			s->dirty = false;
			Barrier();
		} else if (!s->dirty) {
			Validate(*s);
		}
		return s;
	}

	bool SurfaceOverlaps(const Surface &s, u64 off, u64 end) const {
		if (!s.dirty || s.stride <= 0 || s.h <= 0)
			return false;
		const u64 bytes = (u64)s.stride * s.h * (s.fmt == 3 ? 4 : 2);
		if (bytes == 0 || bytes >= VRAM_SIZE)
			return true;
		const u64 start = (u64)((s.addr - VRAM_BASE) & (VRAM_SIZE - 1));
		const u64 stop = start + bytes;
		auto hit = [&](u64 a, u64 b) { return a < end && off < b; };
		if (stop <= VRAM_SIZE)
			return hit(start, stop);
		return hit(start, VRAM_SIZE) || hit(0, stop - VRAM_SIZE);
	}

	bool SamplerReadsSurface(const SamplerState &ss, const Surface &surface) const {
		if (!surface.dirty)
			return false;
		for (int level = 0; level <= ss.maxLevel; ++level) {
			const auto &lv = ss.levels[level];
			if (!lv.ptr)
				continue;
			const u32 addr = FoldAddress(lv.addr);
			if (addr < VRAM_BASE || addr >= VRAM_BASE + VRAM_SIZE)
				continue;
			const u64 start = addr - VRAM_BASE;
			const u64 end = std::min<u64>(start + lv.validBytes, VRAM_SIZE);
			if (SurfaceOverlaps(surface, start, end))
				return true;
		}
		return false;
	}

	void DownloadForSampler(const SamplerState &ss) {
		for (auto &s : surfaces_)
			if (SamplerReadsSurface(ss, *s))
				Download(*s);
	}

	void Download(Surface &s) {
		if (!s.dirty || !s.texture || s.h <= 0 || s.stride <= 0)
			return;
		Barrier();
		const size_t count = (size_t)s.stride * s.h;
		glBindBuffer(GL_SHADER_STORAGE_BUFFER, downloadBuf_);
		glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(count * sizeof(u32)), nullptr, GL_STREAM_READ);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, downloadBuf_);
		glUseProgram(download_);
		SetInt(download_, downloadTexLoc_, 0);
		SetIVec(download_, downloadSizeLoc_, s.stride, s.h);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, s.texture);
		glDispatchCompute((GLuint)((s.stride + 7) / 8), (GLuint)((s.h + 7) / 8), 1);
		Barrier();
		void *mapped = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)(count * sizeof(u32)), GL_MAP_READ_BIT);
		if (!mapped)
			throw std::runtime_error("GLES surface readback failed");
		const u32 *data = (const u32 *)mapped;
		int bpp = s.fmt == 3 ? 4 : 2;
		for (int y = 0; y < s.h; ++y)
			for (int x = 0; x < s.stride; ++x) {
				const size_t i = (size_t)y * s.stride + x;
				u32 value = data[i];
				memcpy(VramPtr() + ((s.addr - VRAM_BASE + (u32)i * bpp) & (VRAM_SIZE - 1)), &value, bpp);
				s.shadow[i] = value;
			}
		glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
		glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
		s.dirty = false;
		++downloads_;
	}

	std::pair<GLuint, bool> Decode(const SamplerState &ss) {
		u32 levels[8];
		int w, h;
		TextureAtlasLayout(ss, levels, &w, &h);
		std::vector<u32> data((size_t)w * h);
		for (int i = 0; i <= ss.maxLevel; ++i)
			DecodeTextureLevel(ss, i, std::min<int>(ss.levels[i].w, 512), std::min<int>(ss.levels[i].h, 512),
							   data.data() + (levels[i] & 65535), w);
		const int wrap = (ss.clampS ? 0 : 1) | (ss.clampT ? 0 : 2);
		const u64 hash = HashBytes(reinterpret_cast<const u8 *>(data.data()), data.size() * sizeof(u32), 0);
		for (auto it = decodedTextures_.begin(); it != decodedTextures_.end(); ++it) {
			if (it->w == w && it->h == h && it->wrap == wrap && it->maxLevel == ss.maxLevel &&
				std::equal(it->levels.begin(), it->levels.end(), levels) && it->hash == hash && it->pixels == data) {
				GLuint texture = it->texture;
				std::rotate(it, it + 1, decodedTextures_.end());
				return { texture, true };
			}
		}
		GLuint t = MakeTexture(w, h, GL_RGBA8UI);
		UploadRGBA8(t, w, h, data.data());
		DecodedTexture image{ t, w, h, wrap, ss.maxLevel, hash, {}, std::move(data) };
		std::copy_n(levels, 8, image.levels.begin());
		const size_t bytes = image.Bytes();
		if (bytes > MAX_DECODED_BYTES)
			return { t, false };
		while (!decodedTextures_.empty() &&
			   (decodedTextures_.size() >= MAX_DECODED_TEXTURES || decodedBytes_ + bytes > MAX_DECODED_BYTES)) {
			decodedBytes_ -= decodedTextures_.front().Bytes();
			glDeleteTextures(1, &decodedTextures_.front().texture);
			decodedTextures_.erase(decodedTextures_.begin());
		}
		decodedBytes_ += bytes;
		decodedTextures_.push_back(std::move(image));
		return { t, true };
	}

	bool Drawable(const BatchPrim *prims, size_t count, const RasterState *states, size_t n, int *height,
				  bool *usesDepth) const {
		bool supported = true;
		*height = 1;
		*usesDepth = false;
		const PixelState &ps = states[0].pix;
		for (size_t i = 0; i < n; ++i) {
			const auto &p = states[i].pix;
			*usesDepth |= p.depthWrite || p.depthTestFunc != GE_COMP_ALWAYS || (p.clearMode && p.depthClear);
		}
		for (size_t i = 0; i < count; ++i) {
			*height = std::max(*height, prims[i].range.y2 / SUBPIX + 1);
			supported &= prims[i].range.x1 >= 0 && prims[i].range.y1 >= 0 && prims[i].range.x2 / SUBPIX < ps.fbStride &&
						 (!*usesDepth || prims[i].range.x2 / SUBPIX < ps.zbStride);
		}
		if (*usesDepth) {
			u32 cb = (u32)*height * ps.fbStride * (ps.fbFormat == 3 ? 4 : 2), zb = (u32)*height * ps.zbStride * 2;
			bool overlap = cb >= VRAM_SIZE || zb >= VRAM_SIZE ||
						   ((ps.fbOffset - ps.zbOffset) & (VRAM_SIZE - 1)) < zb ||
						   ((ps.zbOffset - ps.fbOffset) & (VRAM_SIZE - 1)) < cb;
			supported &= !overlap;
		}
		return supported && ps.fbStride > 0 && (!*usesDepth || ps.zbStride > 0) && *height <= maxTextureSide_ &&
			   ps.fbStride <= maxTextureSide_ && (!*usesDepth || ps.zbStride <= maxTextureSide_);
	}

	void EnsureFramebuffer(int w, int h) {
		if (rbW_ == w && rbH_ == h)
			return;
		glBindRenderbuffer(GL_RENDERBUFFER, rb_);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb_);
		GLenum none = GL_NONE;
		glDrawBuffers(1, &none);
		glReadBuffer(GL_NONE);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			throw std::runtime_error("GLES offscreen framebuffer incomplete");
		rbW_ = w;
		rbH_ = h;
	}

	void Init(const GLESOptions &o) {
		texFilter_ = std::clamp(o.textureFilter, 0, 2);
		scale_ = 1;
		texUpscale_ = 1;
		display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
		if (display_ == EGL_NO_DISPLAY)
			throw std::runtime_error("no EGL display");
		EGLint major = 0, minor = 0;
		if (!eglInitialize(display_, &major, &minor)) {
			display_ = EGL_NO_DISPLAY;
			throw std::runtime_error("eglInitialize failed");
		}
		if (!eglBindAPI(EGL_OPENGL_ES_API))
			throw std::runtime_error("eglBindAPI(EGL_OPENGL_ES_API) failed");
		const EGLint configAttribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
										 EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
										 EGL_RED_SIZE, 8,
										 EGL_GREEN_SIZE, 8,
										 EGL_BLUE_SIZE, 8,
										 EGL_NONE };
		EGLConfig config = nullptr;
		EGLint count = 0;
		if (!eglChooseConfig(display_, configAttribs, &config, 1, &count) || count <= 0)
			throw std::runtime_error("no EGL ES3 config");
		const EGLint contextAttribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
		context_ = eglCreateContext(display_, config, EGL_NO_CONTEXT, contextAttribs);
		if (context_ == EGL_NO_CONTEXT)
			throw std::runtime_error("cannot create EGL ES3 context");
		const EGLint surfaceAttribs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
		surface_ = eglCreatePbufferSurface(display_, config, surfaceAttribs);
		if (surface_ == EGL_NO_SURFACE)
			throw std::runtime_error("cannot create EGL pbuffer");
		if (!eglMakeCurrent(display_, surface_, surface_, context_))
			throw std::runtime_error("eglMakeCurrent failed");
		GLint maxCompute = 0, side = 0;
		glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &maxCompute);
		glGetIntegerv(GL_MAX_TEXTURE_SIZE, &side);
		if (maxCompute <= 0 || side < 1024)
			throw std::runtime_error("OpenGL ES 3.1 compute/texture support is required");
		maxTextureSide_ = std::min<GLint>(side, MAX_TEXTURE_SIDE);
		glGetIntegerv(GL_MAX_VIEWPORT_DIMS, maxViewport_);
		auto glStr = [](GLenum e) {
			const GLubyte *s = glGetString(e);
			return s ? std::string((const char *)s) : std::string();
		};
		glVendor_ = glStr(GL_VENDOR);
		glRenderer_ = glStr(GL_RENDERER);
		glVersion_ = glStr(GL_VERSION);
		LOGI("gles", "%s / %s / %s", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
		for (int fmt = 0; fmt < 4; ++fmt)
			for (int variant = 0; variant < 3; ++variant) {
				const std::string prefix = std::string("#version 310 es\nprecision highp float;\nprecision highp int;\n"
													  "#define PSPC_GL_SERIAL_FRAGMENTS 1\n#define FMT ") +
										   std::to_string(fmt) + "\n#define TEX " + std::to_string(variant == 1) +
										   "\n#define CLEAR " + std::to_string(variant == 2) + "\n";
				const int programIndex = fmt * 4 + variant;
				GLuint &p = programs_[programIndex];
				p = LinkProgram(kVertex, prefix + kGLPixel);
				extentLoc_[programIndex] = glGetUniformLocation(p, "extent");
				scaleLoc_[programIndex] = glGetUniformLocation(p, "scale");
				texLoc_[programIndex] = glGetUniformLocation(p, "tex");
				rttLoc_[programIndex] = glGetUniformLocation(p, "rttTex");
			}
		download_ = LinkProgram(kDownload);
		downloadSizeLoc_ = glGetUniformLocation(download_, "size");
		downloadTexLoc_ = glGetUniformLocation(download_, "srcTex");
		dummyDepth_ = MakeTexture(1, 1);
		dummyTex_ = MakeTexture(1, 1, GL_RGBA8UI);
		const u32 zero = 0;
		UploadRaw(dummyDepth_, 1, 1, &zero);
		UploadRGBA8(dummyTex_, 1, 1, &zero);
		glGenVertexArrays(1, &vao_);
		glBindVertexArray(vao_);
		glGenBuffers(1, &vb_);
		glBindBuffer(GL_ARRAY_BUFFER, vb_);
		const int counts[] = { 2, 2, 4, 4, 3, 1, 1 };
		const int offsets[] = { 0, 8, 16, 20, 24, 36, 40 };
		for (int i = 0; i < 7; ++i) {
			glEnableVertexAttribArray(i);
			if (i == 2 || i == 3 || i == 5) {
				glVertexAttribIPointer(i, counts[i], i == 5 ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE, sizeof(GpuVertex),
									   reinterpret_cast<const void *>((uintptr_t)offsets[i]));
			} else {
				glVertexAttribPointer(i, counts[i], GL_FLOAT, GL_FALSE, sizeof(GpuVertex),
									  reinterpret_cast<const void *>((uintptr_t)offsets[i]));
			}
		}
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glBindVertexArray(0);
		glGenBuffers(1, &sb_);
		glGenBuffers(1, &downloadBuf_);
		glGenFramebuffers(1, &fbo_);
		glGenRenderbuffers(1, &rb_);
		EnsureFramebuffer(16, 16);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glDisable(GL_BLEND);
		glDisable(GL_DITHER);
		glDisable(GL_STENCIL_TEST);
		printStats_ = getenv("PSPC_GPU_STATS") != nullptr;
		while (glGetError() != GL_NO_ERROR) {}
		initialized_ = true;
	}

	void Shutdown() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (!initialized_ && display_ == EGL_NO_DISPLAY)
			return;
		if (batches_)
			LOGI("gles", "shutdown: %llu batches, %llu primitives, %llu downloads",
				 (unsigned long long)batches_, (unsigned long long)prims_, (unsigned long long)downloads_);
		if (display_ != EGL_NO_DISPLAY && context_ != EGL_NO_CONTEXT) {
			eglMakeCurrent(display_, surface_, surface_, context_);
			for (auto &s : surfaces_)
				if (s->texture)
					glDeleteTextures(1, &s->texture);
			surfaces_.clear();
			for (auto &t : decodedTextures_)
				glDeleteTextures(1, &t.texture);
			decodedTextures_.clear();
			decodedBytes_ = 0;
			for (GLuint p : programs_)
				if (p)
					glDeleteProgram(p);
			if (download_)
				glDeleteProgram(download_);
			if (dummyDepth_)
				glDeleteTextures(1, &dummyDepth_);
			if (dummyTex_)
				glDeleteTextures(1, &dummyTex_);
			if (sb_)
				glDeleteBuffers(1, &sb_);
			if (downloadBuf_)
				glDeleteBuffers(1, &downloadBuf_);
			if (vb_)
				glDeleteBuffers(1, &vb_);
			if (vao_)
				glDeleteVertexArrays(1, &vao_);
			if (rb_)
				glDeleteRenderbuffers(1, &rb_);
			if (fbo_)
				glDeleteFramebuffers(1, &fbo_);
			eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		}
		if (display_ != EGL_NO_DISPLAY) {
			if (surface_ != EGL_NO_SURFACE)
				eglDestroySurface(display_, surface_);
			if (context_ != EGL_NO_CONTEXT)
				eglDestroyContext(display_, context_);
		}
		display_ = EGL_NO_DISPLAY;
		context_ = EGL_NO_CONTEXT;
		surface_ = EGL_NO_SURFACE;
		initialized_ = false;
	}

	void DrawBatchImpl(const BatchPrim *prims, size_t count, const RasterState *states, size_t n) {
		if (!count || !n)
			return;
		Current current(*this);
		++batches_;
		prims_ += count;
		int height = 1;
		bool usesDepth = false;
		if (!Drawable(prims, count, states, n, &height, &usesDepth)) {
			for (auto &surface : surfaces_)
				if (surface->dirty)
					Download(*surface);
			for (size_t i = 0; i < count; ++i) {
				const auto &p = prims[i];
				const auto &s = states[p.stateIndex];
				switch (p.type) {
				case PrimType::Triangle:
					DrawTriangle(p.v[0], p.v[1], p.v[2], p.range, s);
					break;
				case PrimType::Rect:
					DrawRectangle(p.v[0], p.v[1], p.range, s);
					break;
				case PrimType::ClearRect:
					ClearRectangle(p.v[0], p.v[1], p.range, s);
					break;
				case PrimType::Line:
					DrawLine(p.v[0], p.v[1], p.range, s);
					break;
				case PrimType::Point:
					DrawPoint(p.v[0], p.range, s);
					break;
				case PrimType::Geometry:
					break;
				}
			}
			return;
		}
		const PixelState &ps = states[0].pix;
		Surface *color = Get(VRAM_BASE + ps.fbOffset, ps.fbStride, ps.fbFormat, height);
		Surface *depth = usesDepth ? Get(VRAM_BASE + ps.zbOffset, ps.zbStride, 4, height) : nullptr;
		BuildVertices(prims, count, states, nullptr);
		FillStates(states, n);
		glBindVertexArray(vao_);
		glBindBuffer(GL_ARRAY_BUFFER, vb_);
		glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(verts_.size() * sizeof(GpuVertex)), verts_.data(), GL_STREAM_DRAW);
		glBindBuffer(GL_SHADER_STORAGE_BUFFER, sb_);
		glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(gpuStates_.size() * sizeof(DrawStateGpu)), gpuStates_.data(),
					 GL_STREAM_DRAW);
		int extentW = 512, extentH = 512;
		while (extentW < color->stride)
			extentW *= 2;
		while (extentH < height)
			extentH *= 2;
		if (extentW > maxViewport_[0] || extentH > maxViewport_[1]) {
			extentW = color->stride;
			extentH = height;
		}
		EnsureFramebuffer(extentW, extentH);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
		glViewport(0, 0, extentW, extentH);
		glEnable(GL_SCISSOR_TEST);
		for (const Segment &seg : segs_) {
			if (!seg.count)
				continue;
			const auto &st = states[seg.state];
			GLuint texture = 0;
			bool cachedTexture = false;
			if (st.enableTextures && !st.pix.clearMode) {
				DownloadForSampler(st.samp);
				auto decoded = Decode(st.samp);
				texture = decoded.first;
				cachedTexture = decoded.second;
			}
			const int x = std::max(0, st.scissor.x1 / SUBPIX), y = std::max(0, st.scissor.y1 / SUBPIX);
			glScissor(x, y, std::max(0, st.scissor.x2 / SUBPIX + 1 - x), std::max(0, st.scissor.y2 / SUBPIX + 1 - y));
			const int programIndex = st.pix.fbFormat * 4 + (st.pix.clearMode ? 2 : st.enableTextures ? 1 : 0);
			const GLuint p = programs_[programIndex];
			glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sb_);
			glUseProgram(p);
			SetFVec(p, extentLoc_[programIndex], (float)extentW, (float)extentH);
			SetUInt(p, scaleLoc_[programIndex], 1);
			SetInt(p, texLoc_[programIndex], 0);
			SetInt(p, rttLoc_[programIndex], 1);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, texture ? texture : dummyTex_);
			glActiveTexture(GL_TEXTURE1);
			glBindTexture(GL_TEXTURE_2D, dummyTex_);
			glBindImageTexture(0, color->texture, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
			glBindImageTexture(1, depth ? depth->texture : dummyDepth_, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
			const GLenum primitive = seg.lines ? GL_LINES : GL_TRIANGLES;
			const u32 vertices = seg.lines ? 2 : 3;
			for (u32 first = seg.first; first < seg.first + seg.count; first += vertices) {
				glDrawArrays(primitive, (GLint)first, (GLsizei)vertices);
				ImageBarrier();
			}
			if (!cachedTexture && texture)
				glDeleteTextures(1, &texture);
		}
		color->dirty = true;
		if (depth)
			depth->dirty = true;
		if (!firstLogged_) {
			firstLogged_ = true;
			LOGI("gles", "first hardware GE batch: %zu primitives", count);
		}
		GLenum err = glGetError();
		if (err != GL_NO_ERROR)
			throw std::runtime_error("GLES GE draw failed: 0x" + std::to_string((unsigned)err));
	}

  public:
	~GLESBackend() override { Shutdown(); }
	const char *Name() const override { return "gles"; }
	void GetInfo(std::string *vendor, std::string *renderer, std::string *version, std::string *driver) const override {
		if (vendor) *vendor = glVendor_;
		if (renderer) *renderer = glRenderer_;
		if (version) *version = glVersion_;
		if (driver) *driver = glDriver_;
	}
	void InitPublic(const GLESOptions &o) { Init(o); }
	void DrawBatch(const BatchPrim *prims, size_t count, const RasterState *states, size_t n) override {
		DrawBatchImpl(prims, count, states, n);
	}
	void SyncRange(u32 addr, u32 size) override {
		if (!size)
			return;
		Current current(*this);
		const u32 a = FoldAddress(addr);
		if (a < VRAM_BASE || a >= VRAM_BASE + VRAM_SIZE)
			return;
		const u64 off = a - VRAM_BASE, end = std::min<u64>(off + size, VRAM_SIZE);
		for (auto &s : surfaces_)
			if (SurfaceOverlaps(*s, off, end))
				Download(*s);
	}
	void Invalidate(u32 addr, u32 size) override {
		(void)addr;
		(void)size;
	}
	void Sync() override {
		Current current(*this);
		for (auto &s : surfaces_)
			if (s->dirty)
				Download(*s);
		++syncs_;
		if ((printStats_ && syncs_ % 300 == 0) || (syncs_ == 1 && !printStats_))
			LOGI("gles", "%llu batches, %llu primitives, %llu downloads",
				 (unsigned long long)batches_, (unsigned long long)prims_, (unsigned long long)downloads_);
	}
	bool GetDisplayImage(u32 addr, int stride, int fmt, int w, int h, std::vector<u32> &out, int *ow, int *oh,
						 int requested) override {
		(void)out;
		(void)ow;
		(void)oh;
		(void)requested;
		if (!addr || w <= 0 || h <= 0)
			return false;
		Current current(*this);
		if (Surface *s = Find(addr, stride, fmt); s && s->dirty)
			Download(*s);
		return false;
	}
};

} // namespace

std::unique_ptr<RenderBackend> CreateGLESBackend(const GLESOptions &options, std::string *error) {
	try {
		auto backend = std::make_unique<GLESBackend>();
		backend->InitPublic(options);
		return backend;
	} catch (const std::exception &e) {
		if (error)
			*error = e.what();
		return {};
	}
}

} // namespace gpu::hw
