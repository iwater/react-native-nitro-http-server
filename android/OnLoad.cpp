#include "RNHttpServerOnLoad.hpp"
#include "rn_http_server.h"
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <fbjni/fbjni.h>
#include <jni.h>
#include <mutex>

namespace {
std::mutex g_assetManagerMutex;
jobject g_globalAssetManagerRef = nullptr;
} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_margelo_nitro_http_1server_NitroHttpServerPackage_nativeSetAssetManager(
    JNIEnv *env, jclass /*clazz*/, jobject assetManager) {
  std::lock_guard<std::mutex> lock(g_assetManagerMutex);

  if (assetManager == nullptr) {
    set_android_asset_manager(nullptr);
    if (g_globalAssetManagerRef != nullptr) {
      env->DeleteGlobalRef(g_globalAssetManagerRef);
      g_globalAssetManagerRef = nullptr;
    }
    return;
  }

  jobject newGlobalRef = env->NewGlobalRef(assetManager);
  if (newGlobalRef == nullptr) {
    return;
  }

  AAssetManager *mgr = AAssetManager_fromJava(env, newGlobalRef);
  if (mgr == nullptr) {
    env->DeleteGlobalRef(newGlobalRef);
    return;
  }

  // Publish the new pointer before releasing the previous global ref.
  set_android_asset_manager(mgr);

  if (g_globalAssetManagerRef != nullptr) {
    env->DeleteGlobalRef(g_globalAssetManagerRef);
  }
  g_globalAssetManagerRef = newGlobalRef;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *) {
  return margelo::nitro::http_server::initialize(vm);
}
