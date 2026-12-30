// SPDX-License-Identifier: GPL-2.0-or-later
//
// JNI hand-off from the Android runtime to the Java HttpBridge used for https:// requests.
#pragma once

#include <jni.h>

namespace hostnet {
// Called once from NativeBridge.nativeInit on a Java thread. Keeps a global reference to the
// HttpBridge class so worker threads can attach and call it for Android's TLS transport.
void BindAndroidHttpJava(JNIEnv *env);
}
