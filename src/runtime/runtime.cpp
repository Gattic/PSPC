// SPDX-License-Identifier: GPL-2.0-or-later
#include "runtime/runtime.h"

#include "common/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <set>
#include <thread>

#include "common/fileutil.h"
#include "common/app_paths.h"
#include "common/crash.h"
#include "common/log.h"
#include "net/crash_upload.h"
#include "pspc_version.h"
#include "fs/block_device.h"
#include "fs/iso_fs.h"
#include "fs/param_sfo.h"
#include "runtime/boot.h"
#include "runtime/core/backtrace.h"
#include "runtime/dialogs/home_menu.h"
#include "runtime/dialogs/osk_dialog.h"
#include "runtime/dialogs/ppge.h"
#include "runtime/core/cpu.h"
#include "runtime/core/dispatch.h"
#include "runtime/core/interp.h"
#include "runtime/core/dcache.h"
#include "runtime/core/memory.h"
#include "runtime/hle/display.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/modules/audio_hle.h"
#include "runtime/hle/modules/modules.h"
#include "runtime/hle/modules/net_hle.h"
#include "runtime/hle/modules/net_selftest.h"
#include "runtime/hle/modules/rtc.h"
#include "runtime/host/host.h"
#include "runtime/io/io.h"
#include "runtime/kernel/module.h"
#include "runtime/kernel/scheduler.h"
#include "runtime/kernel/sysmem.h"
#include "runtime/m33/m33.h"
#include "runtime/m33/vsh_iso.h"
#include "runtime/media/disc.h"
#include "runtime/vsh.h"
#if PSPC_HAVE_GPU
#include "gpu/backend.h"
#include "gpu/ge.h"
#endif
#if PSPC_HAVE_GPU_GL
#include "gpu/hw/opengl_backend.h"
#endif
#if PSPC_HAVE_GPU_GLES
#include "gpu/hw/gles_backend.h"
#endif
#if PSPC_HAVE_GPU_HW
#include "gpu/hw/d3d11_backend.h"
#endif

namespace ctrl {
void OnVblank();
void AddScriptedPress(u32 vblank, u32 buttons, u32 frames);
}
namespace umd {
void NotifyDiscChanged();
void SetDriveEmpty(bool empty);
}

namespace runtime {

namespace {

// Interpreter fallbacks inside AOT-compiled modules, written to <aot dir>/<sha1>.hints so the
// next pspc_build.py run compiles those entry points natively.
std::map<std::string, std::set<u32>> g_aotMisses;
std::string g_aotDirForHints;

void RecordAotMiss(u32 target) {
	kernel::PspModule *m = kernel::ModuleByAddress(target);
	if (!m || !m->aot) return;
	// pspc-recomp drops hints that are misaligned or outside the executable sections (code a patch
	// put into .eh_frame or padding): they would stay interpreted and be recorded on every run.
	if (target & 3) return;
	bool inCode = false;
	for (const auto &r : m->image.codeRanges) inCode |= target >= r.first && target < r.second;
	if (!inCode) return;
	u32 delta = m->image.relocatable ? m->image.lowAddr - m->aotRecompileBase : 0;
	g_aotMisses[HexString(m->sha1.data(), m->sha1.size())].insert(target - delta);
}

void WriteAotHints() {
	for (auto &kv : g_aotMisses) {
		fs::path p = fs::u8path(g_aotDirForHints) / (kv.first + ".hints");
		std::set<u32> all;
		std::vector<u8> old;
		if (ReadWholeFile(p, old)) {
			std::string text(old.begin(), old.end());
			size_t pos = 0;
			while (pos < text.size()) {
				size_t end = text.find('\n', pos);
				if (end == std::string::npos) end = text.size();
				std::string line = text.substr(pos, end - pos);
				if (!line.empty() && line[0] != '#') all.insert((u32)strtoul(line.c_str(), nullptr, 16));
				pos = end + 1;
			}
		}
		size_t known = all.size();
		all.insert(kv.second.begin(), kv.second.end());
		// A newer .hints file marks the DLL out of date in the launchers: rewriting the same list
		// would ask for a rebuild after every run that changes nothing.
		if (all.size() == known) continue;
		std::string out = "# entry points the interpreter reached inside this AOT module\n";
		char buf[16];
		for (u32 a : all) {
			snprintf(buf, sizeof(buf), "%08x\n", a);
			out += buf;
		}
		WriteTextFile(p, out);
		LOGI("AOT", "%zu new interpreter entries recorded in %s", all.size() - known, p.string().c_str());
	}
	g_aotMisses.clear();
}

struct BootTarget {
	std::vector<u8> image;
	std::string pspPath;
	std::string cwd;
	// PARAM.SFO MEMSIZE = 1: the game asks for the PSP-2000's extra user memory, which the
	// firmware grants on a 64 MB model.
	bool largeMemory = false;
	std::string gameId, gameTitle;
};

u32 Rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }

void ReadSfoMeta(const u8 *data, size_t size, BootTarget &bt) {
	vfs::ParamSfo sfo;
	if (!sfo.Parse(data, size)) return;
	bt.largeMemory = sfo.GetInt("MEMSIZE") == 1;
	bt.gameId = sfo.GetString("DISC_ID");
	bt.gameTitle = sfo.GetString("TITLE");
}

std::string FirmwareString(u32 fw) {
	char b[32];
	snprintf(b, sizeof(b), "%u.%u%u", fw >> 24, (fw >> 16) & 0xFF, (fw >> 8) & 0xFF);
	return b;
}

fs::path Host0Root(const Options &o) {
	if (!o.host0Dir.empty()) return fs::u8path(o.host0Dir);
	if (o.file.empty()) {
#ifdef _WIN32
		return ExecutableDir();
#else
		return apppaths::DataRoot() / "host0";
#endif
	}
	return fs::u8path(o.file).parent_path();
}

// host0: path of a host file, relative to the host0 root when the file lies under it.
std::string Host0PathOf(const Options &o, const fs::path &file) {
	std::error_code ec;
	fs::path rel = fs::relative(fs::absolute(file, ec), fs::absolute(Host0Root(o), ec), ec);
	std::string r = ec || rel.empty() ? PathToUtf8(file.filename()) : PathToUtf8(rel);
	std::replace(r.begin(), r.end(), '\\', '/');
	if (r.rfind("..", 0) == 0) r = PathToUtf8(file.filename());
	return "host0:/" + r;
}

bool PrepareBoot(const Options &o, BootTarget &bt) {
	io::Mount("host0", io::MakeHostDevice(PathToUtf8(Host0Root(o)), false));
	if (!o.netSelftest.empty()) {
		// A network test scenario runs instead of an executable (net::selftest::Start).
		bt.pspPath = "host0:/net-selftest";
		bt.cwd = "host0:/";
		return true;
	}
	if (o.vsh) {
		// The XMB: no executable of our own. A disc is in the drive only with --umd.
		bt.pspPath = "flash0:/vsh/module/vshmain.prx";
		bt.cwd = "flash0:/vsh/module/";
		if (!o.umdImage.empty() && !media::MountDisc(o.umdImage)) {
			LOGE("BOOT", "Cannot open disc image %s", o.umdImage.c_str());
			return false;
		}
		return true;
	}
	fs::path file = fs::u8path(o.file);
	std::string ext = ToLower(file.extension().string());
	if (ext == ".iso" || ext == ".cso" || ext == ".zso" || ext == ".dax" || ext == ".jso") {
#ifndef _WIN32
		const bool mounted = o.bootFd >= 0 ? media::MountDiscFd(o.bootFd, PathToUtf8(file))
		                                    : media::MountDisc(PathToUtf8(file));
#else
		const bool mounted = media::MountDisc(PathToUtf8(file));
#endif
		if (!mounted) {
			LOGE("BOOT", "Cannot open disc image %s", o.file.c_str());
			return false;
		}
		bt.pspPath = "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN";
		bt.cwd = "disc0:/PSP_GAME/USRDIR";
		std::vector<u8> sfo;
		if (io::ReadFile("disc0:/PSP_GAME/PARAM.SFO", sfo)) ReadSfoMeta(sfo.data(), sfo.size(), bt);
		if (!io::ReadFile(bt.pspPath, bt.image) || bt.image.empty() || bt.image[0] == 0) {
			// Some discs ship a plain BOOT.BIN alongside the encrypted EBOOT.BIN.
			std::vector<u8> boot;
			if (io::ReadFile("disc0:/PSP_GAME/SYSDIR/BOOT.BIN", boot) && !boot.empty() && boot[0] == 0x7F) {
				bt.image = std::move(boot);
			}
		}
		return !bt.image.empty();
	}
	// A PBP: only DATA.PSP and PARAM.SFO are read (DATA.PSAR can be most of a PSN game).
	u8 pbp[40];
#ifndef _WIN32
	std::unique_ptr<vfs::ByteSource> src = o.bootFd >= 0 ? vfs::OpenFileSource(o.bootFd) : vfs::OpenFileSource(file);
#else
	std::unique_ptr<vfs::ByteSource> src = vfs::OpenFileSource(file);
#endif
	if (src && src->Size() >= sizeof(pbp) && src->ReadAt(0, pbp, sizeof(pbp)) == sizeof(pbp) && memcmp(pbp, "\0PBP", 4) == 0) {
		const u64 size = src->Size();
		const u64 dataPsp = Rd32(&pbp[8 + 6 * 4]), dataPsar = Rd32(&pbp[8 + 7 * 4]);
		const u64 end = dataPsar > dataPsp ? dataPsar : size;
		if (dataPsp >= size || end > size || end - dataPsp > SIZE_MAX / 2) {
			LOGE("BOOT", "Malformed PBP");
			return false;
		}
		bt.image.resize((size_t)(end - dataPsp));
		if (src->ReadAt(dataPsp, bt.image.data(), bt.image.size()) != bt.image.size()) {
			LOGE("BOOT", "Cannot read %s", o.file.c_str());
			return false;
		}
		const u64 sfoOff = Rd32(&pbp[8]), sfoEnd = Rd32(&pbp[12]);
		if (sfoOff < sfoEnd && sfoEnd <= size && sfoEnd - sfoOff <= vfs::kMaxMetadataBytes) {
			std::vector<u8> sfo((size_t)(sfoEnd - sfoOff));
			if (src->ReadAt(sfoOff, sfo.data(), sfo.size()) == sfo.size()) ReadSfoMeta(sfo.data(), sfo.size(), bt);
		}
		bt.pspPath = "ms0:/PSP/GAME/" + PathToUtf8(file.parent_path().filename()) + "/EBOOT.PBP";
		bt.cwd = "host0:/";
		return true;
	}
	std::vector<u8> data;
	bool readOk = false;
	if (src) {
		const u64 size = src->Size();
		if (size <= (u64)SIZE_MAX / 2) {
			data.resize((size_t)size);
			readOk = size == 0 || src->ReadAt(0, data.data(), data.size()) == data.size();
		}
	} else {
		readOk = ReadWholeFile(file, data);
	}
	if (!readOk) {
		LOGE("BOOT", "Cannot read %s", o.file.c_str());
		return false;
	}
	bt.image = std::move(data);
	bt.pspPath = Host0PathOf(o, file);
	bt.cwd = bt.pspPath.substr(0, bt.pspPath.rfind('/') + 1);
	if (!o.umdImage.empty() && !media::MountDisc(o.umdImage)) {
		LOGE("BOOT", "Cannot open disc image %s", o.umdImage.c_str());
		return false;
	}
	return true;
}

// An RGBA8888 image as a 24-bit BMP.
void WriteBmp(const fs::path &path, const std::vector<u32> &px, int w, int h) {
	const int rowBytes = (w * 3 + 3) & ~3;
	std::vector<u8> bmp(54 + (size_t)rowBytes * h);
	auto put32 = [&](size_t at, u32 v) { memcpy(&bmp[at], &v, 4); };
	bmp[0] = 'B';
	bmp[1] = 'M';
	put32(2, (u32)bmp.size());
	put32(10, 54);
	put32(14, 40);
	put32(18, (u32)w);
	put32(22, (u32)h);
	bmp[26] = 1;
	bmp[28] = 24;
	put32(34, (u32)(rowBytes * h));
	for (int y = 0; y < h; y++) {
		u8 *row = &bmp[54 + (size_t)(h - 1 - y) * rowBytes];  // bottom-up
		for (int x = 0; x < w; x++) {
			u32 p = px[(size_t)y * w + x];
			row[x * 3 + 0] = (u8)(p >> 16);
			row[x * 3 + 1] = (u8)(p >> 8);
			row[x * 3 + 2] = (u8)p;
		}
	}
	WriteWholeFile(path, bmp.data(), bmp.size());
}

// --dump-frames: the displayed framebuffer as a 24-bit BMP every N VBlanks (works headless). With an
// upscaling GPU renderer, also what it shows (hires_<vcount>.bmp).
void DumpFrame(const std::string &dir) {
	u32 addr;
	int stride, format;
	display::CurrentFramebuffer(addr, stride, format);
	if (!addr) return;
	std::vector<u32> px;
	char name[32];
#if PSPC_HAVE_GPU
	// (This also writes GPU rendering back to guest memory for the dump below.)
	int hw = 0, hh = 0;
	if (gpu::GetBackendDisplayImage(addr, stride, format, 480, 272, px, &hw, &hh)) {
		snprintf(name, sizeof(name), "hires_%06u.bmp", display::Vcount());
		ppge::Composite(px.data(), hw, hh, display::ShowingGameScreen());
		WriteBmp(fs::u8path(dir) / name, px, hw, hh);
	}
#endif
	display::ConvertFramebuffer(addr, stride, format, 480, 272, px);
	// What the dialogs and the HOME menu draw over it.
	ppge::Composite(px.data(), 480, 272, display::ShowingGameScreen());
	snprintf(name, sizeof(name), "frame_%06u.bmp", display::Vcount());
	WriteBmp(fs::u8path(dir) / name, px, 480, 272);
}

// PSPC_GPU_STATS: GE host time per frame, every 600 VBlanks.
void ReportGpuStats() {
#if PSPC_HAVE_GPU
	static const bool enabled = getenv("PSPC_GPU_STATS") != nullptr;
	static u64 lastNs = 0, lastPrims = 0;
	static std::chrono::steady_clock::time_point lastWall = std::chrono::steady_clock::now();
	if (!enabled || display::Vcount() % 600 != 0) return;
	const gpu::Stats st = gpu::GetStats();
	const auto now = std::chrono::steady_clock::now();
	const double wall = std::chrono::duration<double>(now - lastWall).count();
	LOGI("GPU", "vblank %u: %.2f ms/frame in the GE, %.0f prims/frame, %.1f frames/s wall", display::Vcount(),
	     (double)(st.hostNs - lastNs) / 1e6 / 600.0, (double)(st.prims - lastPrims) / 600.0, wall > 0 ? 600.0 / wall : 0.0);
	lastNs = st.hostNs;
	lastPrims = st.prims;
	lastWall = now;
#endif
}

// The GE renderer's name (Options::renderer, else $PSPC_RENDERER, else software), lower case.
std::string RendererName(const Options &o) {
	std::string name = o.renderer;
	if (name.empty()) {
		const char *env = getenv("PSPC_RENDERER");
		name = env && *env ? env : "software";
	}
	return ToLower(name);
}

#if PSPC_HAVE_GPU
// The GE renderer (Options::renderer). Lives until the process ends.
std::unique_ptr<gpu::RenderBackend> g_renderBackend;

void SetUpRenderer(const Options &o) {
	const std::string name = RendererName(o);
	int scale = o.renderScale;
	if (scale <= 0) {
		const char *env = getenv("PSPC_RENDER_SCALE");
		scale = env ? atoi(env) : 1;
	}
	scale = std::clamp(scale, 1, 16);
	gpu::SetRenderBackend(nullptr);
	if (name == "software" || name == "none")
		return;
#if PSPC_HAVE_GPU_GL
	if (name == "opengl") {
		if (!g_renderBackend) {
			gpu::hw::OpenGLOptions gl;
			gl.scale = scale;
			gl.textureFilter = o.textureFilter == "nearest" ? 1 : o.textureFilter == "linear" ? 2 : 0;
			gl.textureUpscale = o.textureUpscale;
			gl.window = host::NativeWindow();
			gl.vsync = o.vsync;
			std::string error;
			g_renderBackend = gpu::hw::CreateOpenGLBackend(gl, &error);
			if (!g_renderBackend) {
				if (getenv("PSPC_RENDERER_REQUIRE")) Fatal("OpenGL renderer unavailable: %s", error.c_str());
				LOGW("RUNTIME", "OpenGL renderer unavailable (%s); using software", error.c_str());
				return;
			}
			if (gl.window) host::SetFramePresenter([](const u32 *px, int w, int h, int stride) {
				return g_renderBackend && g_renderBackend->PresentImage(px, w, h, stride);
			});
		}
		gpu::SetRenderBackend(g_renderBackend.get());
		return;
	}
#endif
#if PSPC_HAVE_GPU_GLES
	if (name == "gles" || name == "opengl") {
		if (!g_renderBackend) {
			gpu::hw::GLESOptions gl;
			gl.textureFilter = o.textureFilter == "nearest" ? 1 : o.textureFilter == "linear" ? 2 : 0;
			std::string error;
			g_renderBackend = gpu::hw::CreateGLESBackend(gl, &error);
			if (!g_renderBackend) {
				if (getenv("PSPC_RENDERER_REQUIRE")) Fatal("GLES renderer unavailable: %s", error.c_str());
				LOGW("RUNTIME", "GLES renderer unavailable (%s); using software", error.c_str());
				return;
			}
			LOGI("RUNTIME", "Hardware GE renderer: %s", g_renderBackend->Name());
		}
		gpu::SetRenderBackend(g_renderBackend.get());
		return;
	}
#endif
#if PSPC_HAVE_GPU_HW
	if (name == "d3d11" || name == "d3d11-warp") {
		if (!g_renderBackend) {
			gpu::hw::D3D11Options d;
			d.scale = scale;
			d.warp = name == "d3d11-warp";
			d.privateVram = mem::PrivateVramView();
			d.window = host::NativeWindow();
			d.textureFilter = o.textureFilter == "nearest" ? 1 : o.textureFilter == "linear" ? 2 : 0;
			d.textureUpscale = std::clamp(o.textureUpscale, 1, 4);
			if (const char *a = getenv("PSPC_D3D11_ADAPTER")) d.adapter = atoi(a);
			std::string err;
			g_renderBackend = gpu::hw::CreateD3D11Backend(d, &err);
			if (!g_renderBackend) {
				// PSPC_RENDERER_REQUIRE=1 (test runs): no silent fallback.
				if (getenv("PSPC_RENDERER_REQUIRE")) Fatal("D3D11 renderer unavailable: %s", err.c_str());
				LOGW("RUNTIME", "D3D11 renderer unavailable (%s); using the software renderer", err.c_str());
				return;
			}
			// It presents to the window itself, CPU images (software-drawn screens, dialogs) too.
			if (d.window)
				host::SetFramePresenter([](const u32 *px, int w, int h, int stride) {
					return g_renderBackend && g_renderBackend->PresentImage(px, w, h, stride);
				});
		}
		gpu::SetRenderBackend(g_renderBackend.get());
		return;
	}
#endif
	LOGW("RUNTIME", "Unknown renderer \"%s\"; using the software renderer", name.c_str());
}

// The window is about to close: the renderer stops presenting to it.
void ReleaseRendererWindow() {
	host::SetFramePresenter(nullptr);
	if (g_renderBackend) g_renderBackend->ReleaseWindow();
}
#endif

void PublishRendererInfo(const Options &o) {
#if PSPC_HAVE_GPU
	gpu::RenderBackend *active = gpu::GetRenderBackend();
	std::string vendor, renderer, version, driver;
	if (active) active->GetInfo(&vendor, &renderer, &version, &driver);
	crash::SetRendererInfo(RendererName(o), active ? active->Name() : "software", vendor, renderer, version, driver);
#else
	crash::SetRendererInfo(RendererName(o), "software", "", "", "", "");
#endif
}

int RunOnce(const Options &o, BootTarget bt) {
	backtrace::InstallFatalHook();
	if (o.crashReports) {
		crash::Config cc;
		cc.enabled = true;
		cc.dir = crash::DefaultDir();
		cc.process = "runtime";
		cc.endpoint = o.crashServer;
		cc.firmware = FirmwareString(o.firmwareVersion);
		cc.aot = o.aot;
		cc.plugins = o.plugins;
		cc.renderScale = o.renderScale;
		cc.textureFilter = o.textureFilter;
		cc.textureUpscale = o.textureUpscale;
		cc.windowScale = o.windowScale;
		cc.fullscreen = o.fullscreen;
		cc.vsync = o.vsync;
		if (!o.npToken.empty()) cc.secrets.push_back(o.npToken);
		crash::Start(cc);
		crash::SetGuestSnapshotProvider([]() {
			if (auto *t = sched::Current())
				crash::SetGuestSnapshot(t->name.c_str(), t->uid, t->ctx.pc, t->ctx.r[31], t->ctx.r[29],
				                        display::Vcount(), hostsys::MonotonicUs() / 1000);
		});
		const std::string mode = o.vsh ? (o.recovery ? "recovery" : "xmb") : !o.netSelftest.empty() ? "net-selftest" : "game";
		crash::SetGameInfo(bt.gameId, bt.gameTitle, mode);
		auto sdlInfo = host::GetSdlInfo();
		crash::SetHostInfo(sdlInfo.version, sdlInfo.video_driver, sdlInfo.audio_driver);
		PublishRendererInfo(o);
#if !defined(__ANDROID__)
		static bool uploadScheduled = false;
		if (!uploadScheduled) {
			uploadScheduled = true;
			crash::UploadPendingAsync(crash::DefaultDir(), crash::ResolveEndpoint(o.crashServer),
			                          std::string("PSPC/") + PSPC_VERSION, cc.secrets, cc.home);
		}
#endif
	} else {
		crash::ClearQueue(crash::DefaultDir());
	}
	if (!mem::Init((u32)o.ramMB << 20)) Fatal("Cannot reserve guest memory");
	const bool xmb = o.vsh && o.bootPath.empty() && o.netSelftest.empty();
	const bool largeMemory = o.largeUserMemory >= 0 ? o.largeUserMemory != 0 : xmb || bt.largeMemory;
	if (bt.largeMemory && o.largeUserMemory < 0) LOGI("BOOT", "PARAM.SFO MEMSIZE=1: extra user memory");
	kernel::InitMemoryPartitions(mem::g_ramSize, largeMemory, o.userMemEnd);
	kernel::g_firmwareVersion = o.firmwareVersion;
	cpu::Init();
	cpu::SetStrictMemory(o.strictMemory);
	dispatch::Init();
	hle::Init();
	if (!o.dataDir.empty()) hle::LoadNidDatabase(fs::u8path(o.dataDir) / "nids.csv");
	hle::RegisterAllModules();
#if PSPC_HAVE_GPU
	// "none": display lists run, nothing is drawn (a dedicated game server that nobody watches).
	gpu::SetDrawing(RendererName(o) != "none");
	if (RendererName(o) == "none")
		LOGI("RUNTIME", "Renderer none: display lists run, nothing is drawn");
	SetUpRenderer(o);
	PublishRendererInfo(o);
#endif
	sched::Init(o.fastTime);
	io::Init();
	io::Mount("ms0", io::MakeHostDevice(o.memstickDir, false));
	// Not with --no-plugins: test runs must neither see nor write into the player's plugins folder.
	if (o.plugins && !o.pluginsDir.empty() && io::AddHostFallback("ms0", o.pluginsDir))
		LOGI("M33", "Plugins folder %s overlays ms0:", o.pluginsDir.c_str());
	io::Mount("flash0", io::MakeHostDevice(o.flash0Dir, true));
	io::Mount("flash1", io::MakeHostDevice(o.flash1Dir, false));
	// --test-as-psp: no emulator devices, as on a PSP. pspautotests then show their output on the
	// screen, write it to host0:/__testoutput.txt only, and start the threads they start there.
	if (!o.testAsPsp) {
		io::Mount("emulator", io::MakeEmulatorDevice(o.hasDisplayForTests));
		io::Mount("kemulator", io::MakeEmulatorDevice(o.hasDisplayForTests));
	}
	io::SetTestOutput(o.testOutput);
	io::SetHost0RawNames(o.host0RawNames);
	mem::g_edramMirrors = o.edramMirrors;
	dcache::g_enabled = o.dcacheModel;
	dcache::Reset();
	kernel::SetAotCacheDir(o.aotDir);
	kernel::SetAotEnabled(o.aot);
	g_aotDirForHints = o.aotDir;
	dispatch::SetMissHook(&RecordAotMiss);
	kernel::SetDecryptTool(o.decryptTool);
	kernel::SetDecryptCacheDir(o.decryptCacheDir);

	// Re-mount host0/disc0 for this run (PrepareBoot mounted them before io::Init cleared them).
	io::Mount("host0", io::MakeHostDevice(PathToUtf8(Host0Root(o)), false));
	if (!o.host0Extra.empty() && !io::AddHostFallback("host0", o.host0Extra))
		LOGW("BOOT", "--host0-extra %s: not a folder", o.host0Extra.c_str());
	media::RemountDiscIfAny();
	io::SetCwd(bt.cwd);

	display::Init();
	for (const Options::Press &p : o.presses) ctrl::AddScriptedPress(p.vblank, p.buttons, p.frames);
	utility::SetHeadlessOskText(o.oskText);
	net::Config netConfig;
	netConfig.enabled = o.network;
	netConfig.adhocServer = o.adhocServer;
	netConfig.npServer = o.npServer;
	netConfig.npOnlineId = o.npOnlineId;
	netConfig.npToken = o.npToken;
	netConfig.infraDns = o.infraDns;
	netConfig.gamePort = o.gamePort;
	netConfig.dataDir = o.dataDir;
	net::Configure(netConfig);
	if (o.rtcBase) rtc::SetBootTime(o.rtcBase);
	std::string dumpDir;
	if (!o.dumpFramesDir.empty()) {
		std::error_code ec;
		fs::create_directories(fs::u8path(o.dumpFramesDir), ec);
		dumpDir = o.dumpFramesDir;
	}
	const u32 dumpEvery = (u32)std::max(1, o.dumpEvery);
	const u32 exitVblank = o.exitVblank;
	display::SetVblankHook([dumpDir, dumpEvery, exitVblank]() {
		ctrl::OnVblank();
		ReportGpuStats();
		const u32 v = display::Vcount();
		if (crash::Enabled()) {
			if (auto *t = sched::Current()) {
				crash::SetGuestSnapshot(t->name.c_str(), t->uid, t->ctx.pc, t->ctx.r[31], t->ctx.r[29], v,
				                        hostsys::MonotonicUs() / 1000);
			}
		}
		if (!dumpDir.empty() && v % dumpEvery == 0) DumpFrame(dumpDir);
		// After that VBlank's frame is dumped: the same stopping point in game time whatever the
		// host's speed (checkpoint runs of tools/smoke_games.py).
		if (exitVblank && v == exitVblank) {
			LOGI("RUNTIME", "Stopping at VBlank %u", v);
			sched::RequestStop(124);
		}
	});

	// A sceKernelLoadExec relaunch boots the requested guest path, with every device mounted as
	// for the original program.
	std::vector<u8> bootArgs;
	if (!o.bootPath.empty()) {
		std::vector<u8> image;
		if (!io::ReadFile(o.bootPath, image) || image.empty()) {
			LOGE("BOOT", "LoadExec target %s not found", o.bootPath.c_str());
			return 2;
		}
		bt.image = std::move(image);
		bt.pspPath = o.bootPath;
		bt.cwd = o.bootPath.substr(0, o.bootPath.rfind('/') + 1);
		io::SetCwd(bt.cwd);
		if (!o.bootArgsFile.empty()) ReadWholeFile(fs::u8path(o.bootArgsFile), bootArgs);
	}

	// The M33 layer: config.se, kernel NID resolver, plugins (docs/m33-behaviors.md).
	vsh::SetActive(o.vsh && o.bootPath.empty());
	vsh::SetReturnToXmb(!vsh::Active() && o.returnToVsh);
	// HOME in a game: the HOME menu (the XMB handles HOME itself).
	homemenu::Install(!vsh::Active());
	m33::BootInfo bi;
	bi.fromDisc = bt.pspPath.rfind("disc0:", 0) == 0;
	bi.apitype = vsh::Active() ? m33::APITYPE_VSH : bi.fromDisc ? m33::APITYPE_GAME_UMD : m33::APITYPE_GAME_MS;
	bi.initFileName = bt.pspPath;
	m33::Init(o.flash1Dir, bi);
	if (!o.dataDir.empty()) m33::RegisterNidResolver((fs::u8path(o.dataDir) / "m33_nid_resolver.csv").string());
	if (o.plugins) m33::LoadPlugins(o.dataDir.empty() ? std::string() : (fs::u8path(o.dataDir) / "fw_boot_modules.csv").string());

	if (!o.netSelftest.empty()) {
		if (net::selftest::Start(o.netSelftest) < 0) return 2;
	} else if (vsh::Active()) {
		// No disc unless one was given: the XMB shows an empty drive. UMD images in ms0:/ISO and
		// in pspc's Games folder show in the Game menu (M33 vshctrl).
		umd::SetDriveEmpty(!media::HaveDisc());
		m33::InstallIsoBrowser({o.gamesDir});
		io::Mount("msstor0p1", io::MakeMsStorDevice());
		io::Mount("msstor0", io::MakeMsStorDevice());
		{
			// The second memory stick the Saved Data Utility copies to: ms1 next to ms0.
			fs::path ms = fs::u8path(o.memstickDir);
			std::string name = PathToUtf8(ms.filename());
			if (name.empty()) name = PathToUtf8(ms.parent_path().filename()), ms = ms.parent_path();
			const std::string other = !name.empty() && name.back() == '0' ? name.substr(0, name.size() - 1) + "1" : name + "_2";
			io::SetOtherMemoryStick(PathToUtf8(ms.parent_path() / fs::u8path(other)));
		}
		if (!o.vshArgsFile.empty()) {
			// Back from a game the XMB launched: its vshmain_args, which LoadExec kept.
			std::vector<u8> vshArgs;
			if (ReadWholeFile(fs::u8path(o.vshArgsFile), vshArgs)) vsh::SetVshmainArgs(std::move(vshArgs));
			std::error_code ec;
			fs::remove(fs::u8path(o.vshArgsFile), ec);
		}
		if (vsh::Boot(o.recovery) < 0) return 2;
	} else {
		SceUID mod = boot::BootModule(bt.image, bt.pspPath, bootArgs);
		if (mod < 0) {
			LOGE("BOOT", "Failed to load %s: %08x", bt.pspPath.c_str(), mod);
			return 2;
		}
	}
	int rc = sched::Run();
	LOGI("RUNTIME", "Exited with code %d after %llu interpreted instructions, %u bad memory accesses", rc,
	     (unsigned long long)interp::InstructionCount(), mem::BadAccessCount());
	if (logging::g_level <= LogLevel::Info) hle::DumpUnimplementedStats();
	WriteAotHints();
	if (crash::Enabled()) {
		crash::SetGuestSnapshotProvider(nullptr);
		crash::Stop();
	}
	return rc;
}

std::string g_relaunchTarget;
std::string g_loadExecPath, g_loadExecArgsFile;
bool g_exitToVsh = false;
std::string g_vshArgsFile;

}  // namespace

bool TakeExitToVsh() {
	bool r = g_exitToVsh;
	g_exitToVsh = false;
	return r;
}

bool TakeVshArgsFile(std::string &file) {
	if (g_vshArgsFile.empty()) return false;
	file = g_vshArgsFile;
	g_vshArgsFile.clear();
	return true;
}

bool TakeRelaunch(std::string &hostFile) {
	if (g_relaunchTarget.empty()) return false;
	hostFile = g_relaunchTarget;
	g_relaunchTarget.clear();
	return true;
}

bool TakeLoadExecRelaunch(std::string &pspPath, std::string &argsFile) {
	if (g_loadExecPath.empty()) return false;
	pspPath = g_loadExecPath;
	argsFile = g_loadExecArgsFile;
	g_loadExecPath.clear();
	return true;
}

int Run(const Options &o) {
	host::Config hc;
	hc.headless = o.headless;
	hc.windowScale = o.windowScale;
	hc.title = o.vsh && o.file.empty() ? std::string("PSPC - XMB") : "PSPC - " + PathToUtf8(fs::u8path(o.file).filename());
	hc.fullscreen = o.fullscreen;
	hc.vsync = o.vsync;
	hc.volume = o.volume;
	hc.keys = o.keyBindings;
	hc.pads = o.padBindings;
	hc.padStick = o.padStick;
	hc.screenshotDir = o.screenshotDir;
	hc.gpuPresent = RendererName(o).rfind("d3d11", 0) == 0 || RendererName(o) == "opengl";
	{
		// Screenshot names: the game file's name (its folder's for EBOOT.PBP).
		fs::path f = fs::u8path(o.file.empty() ? std::string("xmb") : o.file);
		std::string name = PathToUtf8(ToLower(PathToUtf8(f.filename())) == "eboot.pbp" ? f.parent_path().filename() : f.stem());
		for (char &ch : name)
			if (strchr("<>:\"/\\|?* ", ch)) ch = '_';
		if (!name.empty()) hc.gameName = name;
	}

	std::atomic<bool> finished{false};
	std::thread watchdog;
	if (o.timeoutSec > 0) {
		watchdog = std::thread([&]() {
			for (int i = 0; i < o.timeoutSec * 10 && !finished; i++) hostsys::SleepMs(100);
			if (!finished) {
				LOGW("RUNTIME", "Timeout after %d s", o.timeoutSec);
				sched::PostFromHost([]() { sched::RequestStop(124); });
				// The emulation thread may be stuck somewhere that never looks at host posts.
				for (int i = 0; i < 50 && !finished; i++) hostsys::SleepMs(100);
				if (!finished) {
					fprintf(stderr, "[FATAL] Emulation did not stop within 5 s of the timeout; terminating\n");
					fflush(stdout);
					fflush(stderr);
					logging::Shutdown();
					std::_Exit(124);
				}
			}
		});
	}

	if (!o.dumpAudio.empty()) {
		fs::path p = fs::u8path(o.dumpAudio);
		if (!p.parent_path().empty()) {
			std::error_code ec;
			fs::create_directories(p.parent_path(), ec);
		}
		audiohle::OpenAudioDump(o.dumpAudio);
	}
	int rc = host::Run(
		hc,
		[&]() -> int {
			BootTarget bt;
			io::Init();
			if (!PrepareBoot(o, bt)) return 2;
			int code = RunOnce(o, bt);
#if PSPC_HAVE_GPU
			ReleaseRendererWindow();
#endif
			std::string next;
			std::vector<u8> args;
			if (code == boot::kExitLoadExec && boot::TakeLoadExecRequest(next, args)) {
				// LoadExec needs a full reset (fresh memory and kernel objects): the frontend starts a
				// new process that boots `next`. The argument block travels in a temp file.
				fs::path argsFile = fs::temp_directory_path() / ("pspc_loadexec_" + std::to_string(hostsys::ProcessId()) + ".bin");
				if (!args.empty()) WriteWholeFile(argsFile, args.data(), args.size());
				LOGI("RUNTIME", "sceKernelLoadExec(%s): restarting", next.c_str());
				g_loadExecPath = next;
				g_loadExecArgsFile = args.empty() ? "" : PathToUtf8(argsFile);
				code = 0;
			}
			// M33's LoadExecVSH family (and the XMB launching a game) swap the host file.
			std::string m33next;
			if (m33::TakeRelaunch(m33next)) {
				LOGI("RUNTIME", "LoadExec %s: restarting", m33next.c_str());
				g_relaunchTarget = m33next;
				code = 0;
				// The XMB's own state goes with the game and comes back to vshmain (--vsh-args).
				std::vector<u8> vshArgs;
				if (m33::TakeVshmainArgs(vshArgs)) {
					fs::path f = fs::temp_directory_path() / ("pspc_vshargs_" + std::to_string(hostsys::ProcessId()) + ".bin");
					if (WriteWholeFile(f, vshArgs.data(), vshArgs.size())) g_vshArgsFile = PathToUtf8(f);
				}
			}
			if (m33::TakeExitToVsh()) {
				g_exitToVsh = true;
				code = 0;
			}
			// Pool destructors return guest memory to the partition allocators. Destroy
			// them now, not after those allocators in cross-TU static destruction.
			kernel::DestroyAll();
			return code;
		},
		[]() { sched::PostFromHost([]() { sched::RequestStop(0); }); });
	finished = true;
	if (watchdog.joinable()) watchdog.join();
	audiohle::CloseAudioDump();
	logging::Shutdown();
	return rc;
}

}  // namespace runtime
