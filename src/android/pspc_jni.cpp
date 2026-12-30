// SPDX-License-Identifier: GPL-2.0-or-later
//
// JNI bridge for the PSPC Android app: library inspection, emulator lifecycle, surface/input
// handoff and runtime options. Java owns the UI and storage permissions; SAF documents are
// handed to the runtime as duplicated open descriptors and described through the same bridge.
#include <android/native_window_jni.h>
#include <jni.h>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/app_paths.h"
#include "common/crash.h"
#include "common/fileutil.h"
#include "common/log.h"
#include "frontend/game_library.h"
#include "fs/block_device.h"
#include "net/http_android_bridge.h"
#include "net/np_client.h"
#include "runtime/host/android_host.h"
#include "runtime/host/host.h"
#include "runtime/runtime.h"

namespace {

std::mutex g_runMutex;
std::condition_variable g_runCv;
bool g_runActive = false;
std::atomic<bool> g_emulationRunning{false};
std::atomic<int> g_exitCode{0};
std::atomic<bool> g_initialized{false};

std::string ToString(JNIEnv *env, jstring value) {
	if (!value) return {};
	const char *utf = env->GetStringUTFChars(value, nullptr);
	if (!utf) return {};
	std::string out(utf);
	env->ReleaseStringUTFChars(value, utf);
	return out;
}

jstring NewString(JNIEnv *env, const std::string &value) {
	return env->NewStringUTF(value.c_str());
}

jobject MakeEntry(JNIEnv *env, const frontend::GameInfo &game) {
	jclass cls = env->FindClass("org/gattic/pspc/GameEntry");
	if (!cls) return nullptr;
	jmethodID ctor = env->GetMethodID(cls, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;J)V");
	if (!ctor) {
		env->DeleteLocalRef(cls);
		return nullptr;
	}
	jstring path = NewString(env, PathToUtf8(game.path));
	jstring title = NewString(env, game.title);
	jstring id = NewString(env, game.id);
	jobject obj = env->NewObject(cls, ctor, path, title, id, (jlong)game.size);
	env->DeleteLocalRef(path);
	env->DeleteLocalRef(title);
	env->DeleteLocalRef(id);
	env->DeleteLocalRef(cls);
	return obj;
}

void RunGame(std::string file, std::string memstick, std::string flash0, std::string flash1, std::string host0,
             std::string dataDir, std::string cacheDir, std::string decryptTool, std::string adhocServer,
             std::string npServer, std::string npOnlineId, std::string npToken, int volume, bool network,
             u32 firmwareVersion, int fileFd, bool crashReports) {
	auto setDone = []() {
		g_emulationRunning.store(false);
		std::lock_guard<std::mutex> lock(g_runMutex);
		g_runActive = false;
		g_runCv.notify_all();
	};
	logging::Init(LogLevel::Info, nullptr);
	runtime::Options base;
	base.file = file;
	base.bootFd = fileFd;
	base.headless = false;
	base.aot = false;  // Android builds run interpreted; native modules need the host compiler.
	base.renderer = "gles";  // GLES 3.1 hardware GE renderer; falls back to software when unavailable.
	base.memstickDir = memstick;
	base.flash0Dir = flash0;
	base.flash1Dir = flash1;
	base.host0Dir = host0;
	base.aotDir = cacheDir + "/aot";
	base.decryptCacheDir = cacheDir + "/decrypted";
	base.dataDir = dataDir;
	base.decryptTool = decryptTool;
	base.screenshotDir = dataDir + "/screenshots";
	base.plugins = true;
	base.pluginsDir.clear();
	base.network = network;
	base.adhocServer = adhocServer.empty() ? "localhost" : adhocServer;
	base.npServer = npServer;
	base.npOnlineId = npOnlineId;
	base.npToken = npToken;
	base.volume = volume;
	base.firmwareVersion = firmwareVersion;
	base.windowScale = 2;
	base.vsync = true;
	base.fullscreen = true;
	base.crashReports = crashReports;

	runtime::Options opts = base;
	int rc = 0;
	for (int restart = 0; restart < 8; ++restart) {
		rc = runtime::Run(opts);
		std::string next, bootPath, argsFile;
		bool m33 = runtime::TakeRelaunch(next);
		bool loadExec = !m33 && runtime::TakeLoadExecRelaunch(bootPath, argsFile);
		bool toVsh = !m33 && !loadExec && runtime::TakeExitToVsh() && opts.returnToVsh;
		if (m33) {
			opts.file = next;
			opts.bootFd = -1;
			opts.bootPath.clear();
			opts.bootArgsFile.clear();
			logging::Init(LogLevel::Info, nullptr);
			continue;
		}
		if (loadExec) {
			opts.bootPath = bootPath;
			opts.bootArgsFile = argsFile;
			logging::Init(LogLevel::Info, nullptr);
			continue;
		}
		if (toVsh) break;  // the XMB is not booted by the Android launcher
		break;
	}
	g_exitCode.store(rc);
	setDone();
}

}  // namespace

extern "C" {

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeInit(JNIEnv *env, jclass, jstring root) {
	const std::string dir = ToString(env, root);
	apppaths::SetAndroidRoot(dir);
	std::error_code ec;
	std::filesystem::create_directories(dir + "/config", ec);
	std::filesystem::create_directories(dir + "/data", ec);
	std::filesystem::create_directories(dir + "/cache", ec);
	std::filesystem::create_directories(dir + "/state", ec);
	std::filesystem::create_directories(dir + "/data/ms0", ec);
	std::filesystem::create_directories(dir + "/data/flash0", ec);
	std::filesystem::create_directories(dir + "/data/flash1", ec);
	std::filesystem::create_directories(dir + "/cache/aot", ec);
	std::filesystem::create_directories(dir + "/cache/decrypted", ec);
	std::filesystem::create_directories(dir + "/data/screenshots", ec);
	std::filesystem::create_directories(dir + "/state/crashes/incoming", ec);
	std::filesystem::create_directories(dir + "/state/crashes/reports", ec);
	crash::FinalizePending(crash::DefaultDir());
	crash::Prune(crash::DefaultDir());
	hostnet::BindAndroidHttpJava(env);
	logging::Init(LogLevel::Info, nullptr);
	g_initialized.store(true);
}

JNIEXPORT jobjectArray JNICALL Java_org_gattic_pspc_NativeBridge_nativeScanGames(JNIEnv *env, jclass, jstring directory) {
	if (!g_initialized.load()) return nullptr;
	try {
		const auto games = frontend::ScanGames(std::filesystem::u8path(ToString(env, directory)));
		jclass cls = env->FindClass("org/gattic/pspc/GameEntry");
		if (!cls) return nullptr;
		jobjectArray result = env->NewObjectArray((jsize)games.size(), cls, nullptr);
		for (size_t i = 0; i < games.size(); ++i) {
			jobject entry = MakeEntry(env, games[i]);
			if (entry) {
				env->SetObjectArrayElement(result, (jsize)i, entry);
				env->DeleteLocalRef(entry);
			}
		}
		env->DeleteLocalRef(cls);
		return result;
	} catch (const std::exception &e) {
		LOGE("ANDROID", "ScanGames(%s) failed: %s", ToString(env, directory).c_str(), e.what());
		return nullptr;
	}
}

JNIEXPORT jobject JNICALL Java_org_gattic_pspc_NativeBridge_nativeDescribeGame(JNIEnv *env, jclass, jstring path) {
	if (!g_initialized.load()) return nullptr;
	frontend::GameInfo game;
	try {
		if (!frontend::DescribeGame(std::filesystem::u8path(ToString(env, path)), game)) return nullptr;
	} catch (const std::exception &e) {
		LOGE("ANDROID", "DescribeGame failed: %s", e.what());
		return nullptr;
	}
	return MakeEntry(env, game);
}

JNIEXPORT jbyteArray JNICALL Java_org_gattic_pspc_NativeBridge_nativeReadIcon(JNIEnv *env, jclass, jstring path) {
	std::vector<u8> icon;
	if (g_initialized.load()) {
		frontend::GameInfo game;
		try {
			if (frontend::DescribeGame(std::filesystem::u8path(ToString(env, path)), game)) icon = std::move(game.icon);
		} catch (const std::exception &e) {
			LOGE("ANDROID", "ReadIcon failed: %s", e.what());
		}
	}
	jbyteArray result = env->NewByteArray((jsize)icon.size());
	if (result && !icon.empty()) env->SetByteArrayRegion(result, 0, (jsize)icon.size(), (const jbyte *)icon.data());
	return result;
}

JNIEXPORT jobject JNICALL Java_org_gattic_pspc_NativeBridge_nativeDescribeGameFd(JNIEnv *env, jclass, jint fd,
                                                                                  jstring displayName) {
	if (!g_initialized.load()) return nullptr;
	frontend::GameInfo game;
	try {
		std::filesystem::path name = std::filesystem::u8path(ToString(env, displayName));
		if (!frontend::DescribeGame(vfs::OpenFileSource((int)fd), name, game)) {
			LOGE("ANDROID", "DescribeGameFd(%s) failed (fd %d)", name.string().c_str(), (int)fd);
			return nullptr;
		}
	} catch (const std::exception &e) {
		LOGE("ANDROID", "DescribeGameFd failed: %s", e.what());
		return nullptr;
	}
	jobject entry = MakeEntry(env, game);
	if (!entry) LOGE("ANDROID", "DescribeGameFd MakeEntry failed");
	return entry;
}

JNIEXPORT jbyteArray JNICALL Java_org_gattic_pspc_NativeBridge_nativeReadIconFd(JNIEnv *env, jclass, jint fd,
                                                                                  jstring displayName) {
	std::vector<u8> icon;
	if (g_initialized.load()) {
		frontend::GameInfo game;
		try {
			std::filesystem::path name = std::filesystem::u8path(ToString(env, displayName));
			if (frontend::DescribeGame(vfs::OpenFileSource((int)fd), name, game)) icon = std::move(game.icon);
		} catch (const std::exception &e) {
			LOGE("ANDROID", "ReadIconFd failed: %s", e.what());
		}
	}
	jbyteArray result = env->NewByteArray((jsize)icon.size());
	if (result && !icon.empty()) env->SetByteArrayRegion(result, 0, (jsize)icon.size(), (const jbyte *)icon.data());
	return result;
}

jobjectArray NpResultArray(JNIEnv *env, const np::Result &result, const std::string &server, const std::string &onlineId,
                           const std::string &token) {
	jclass stringClass = env->FindClass("java/lang/String");
	if (!stringClass) return nullptr;
	jobjectArray out = env->NewObjectArray(5, stringClass, nullptr);
	env->DeleteLocalRef(stringClass);
	if (!out) return nullptr;
	const std::string fields[5] = {result.ok ? "1" : "0", result.message, server, onlineId, token};
	for (int i = 0; i < 5; ++i) {
		jstring value = NewString(env, fields[i]);
		env->SetObjectArrayElement(out, i, value);
		env->DeleteLocalRef(value);
	}
	return out;
}

JNIEXPORT jobjectArray JNICALL Java_org_gattic_pspc_NativeBridge_nativeNpAccount(
	JNIEnv *env, jclass, jstring server, jstring onlineId, jstring password, jboolean create) {
	const std::string serverText = ToString(env, server);
	const std::string id = ToString(env, onlineId);
	const std::string pass = ToString(env, password);
	try {
		np::NetworkClient client(serverText);
		client.timeoutMs = 8000;
		np::Profile profile;
		std::string token;
		np::Result result;
		std::string name;
		bool registration = true;
		result = client.Info(&name, &registration);
		if (result && create && !registration) {
			result.ok = false;
			result.message = name + " doesn't accept new accounts.";
		}
		if (result) result = create ? client.Register(id, pass, "us", &profile, &token)
		                            : client.SignIn(id, pass, &profile, &token);
		return NpResultArray(env, result, client.Server(), result ? profile.onlineId : "", token);
	} catch (const std::exception &e) {
		LOGE("ANDROID", "NpAccount failed: %s", e.what());
		np::Result result;
		result.message = e.what();
		return NpResultArray(env, result, serverText, "", "");
	}
}

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeNpSignOut(JNIEnv *env, jclass, jstring server, jstring token) {
	try {
		np::NetworkClient client(ToString(env, server), ToString(env, token));
		client.timeoutMs = 5000;
		client.SignOut();
	} catch (const std::exception &e) {
		LOGE("ANDROID", "NpSignOut failed: %s", e.what());
	}
}

JNIEXPORT jint JNICALL Java_org_gattic_pspc_NativeBridge_nativeStart(
	JNIEnv *env, jclass, jstring file, jstring memstick, jstring flash0, jstring flash1, jstring host0,
	jstring dataDir, jstring cacheDir, jstring decryptTool, jstring adhocServer, jstring npServer,
	jstring npOnlineId, jstring npToken, jint volume, jboolean network, jint firmwareVersion, jint fileFd,
	jboolean crashReports) {
	if (!g_initialized.load()) return -2;
	{
		std::lock_guard<std::mutex> lock(g_runMutex);
		if (g_runActive) return -1;
		g_runActive = true;
		g_emulationRunning.store(true);
	}
	g_exitCode.store(0);
	// Clear any stale frame from an earlier run.
	const std::string args[13] = {
		ToString(env, file),       ToString(env, memstick),   ToString(env, flash0),      ToString(env, flash1),
		ToString(env, host0),      ToString(env, dataDir),     ToString(env, cacheDir),    ToString(env, decryptTool),
		ToString(env, adhocServer), ToString(env, npServer),   ToString(env, npOnlineId),  ToString(env, npToken),
	};
	std::thread(RunGame, args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7], args[8], args[9],
	            args[10], args[11], (int)volume, (bool)network, (u32)firmwareVersion, (int)fileFd,
	            (bool)crashReports)
		.detach();
	return 0;
}

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeStop(JNIEnv *, jclass) { host::RequestQuit(); }

JNIEXPORT jboolean JNICALL Java_org_gattic_pspc_NativeBridge_nativeIsRunning(JNIEnv *, jclass) {
	return g_emulationRunning.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_org_gattic_pspc_NativeBridge_nativeExitCode(JNIEnv *, jclass) {
	return g_exitCode.load();
}

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeSetSurface(JNIEnv *env, jclass, jobject surface) {
	if (!surface) {
		androidhost::SetWindow(nullptr);
		return;
	}
	ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
	// Ownership of the acquired window reference passes to the renderer.
	androidhost::SetWindow(window);
}

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeSetInput(JNIEnv *, jclass, jint buttons, jint lx,
                                                                         jint ly) {
	androidhost::SetInput((u32)buttons, (int)lx, (int)ly);
}

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeSetVolume(JNIEnv *, jclass, jint volume) {
	host::SetVolume((int)volume);
}

JNIEXPORT void JNICALL Java_org_gattic_pspc_NativeBridge_nativeRequestScreenshot(JNIEnv *, jclass) {
	androidhost::RequestScreenshot();
}

}  // extern "C"
