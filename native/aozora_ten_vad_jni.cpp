#include <dlfcn.h>
#include <jni.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace {

using TenVadHandle = void*;
using TenVadCreateFn = int (*)(TenVadHandle* handle, size_t hop_size, float threshold);
using TenVadProcessFn = int (*)(TenVadHandle handle, const int16_t* audio_data,
                                size_t audio_data_length, float* out_probability, int* out_flag);
using TenVadDestroyFn = int (*)(TenVadHandle* handle);
using TenVadGetVersionFn = const char* (*)(void);

struct TenVadApi {
  bool attempted = false;
  bool loaded = false;
  void* library = nullptr;
  TenVadCreateFn create = nullptr;
  TenVadProcessFn process = nullptr;
  TenVadDestroyFn destroy = nullptr;
  TenVadGetVersionFn get_version = nullptr;
};

struct TenVadInstance {
  TenVadHandle handle = nullptr;
  size_t hop_size = 0;
};

std::mutex g_api_mutex;
TenVadApi g_api;

const TenVadApi* ensureApiLoaded() {
  std::lock_guard<std::mutex> lock(g_api_mutex);
  if (g_api.attempted) {
    return g_api.loaded ? &g_api : nullptr;
  }
  g_api.attempted = true;

  // Reuse the handle already loaded by Kotlin System.loadLibrary("ten_vad") if present.
  void* library = dlopen("libten_vad.so", RTLD_NOW | RTLD_NOLOAD);
  if (!library) {
    library = dlopen("libten_vad.so", RTLD_NOW | RTLD_LOCAL);
  }
  if (!library) {
    return nullptr;
  }

  auto create_fn = reinterpret_cast<TenVadCreateFn>(dlsym(library, "ten_vad_create"));
  auto process_fn = reinterpret_cast<TenVadProcessFn>(dlsym(library, "ten_vad_process"));
  auto destroy_fn = reinterpret_cast<TenVadDestroyFn>(dlsym(library, "ten_vad_destroy"));
  auto version_fn = reinterpret_cast<TenVadGetVersionFn>(dlsym(library, "ten_vad_get_version"));
  if (!create_fn || !process_fn || !destroy_fn || !version_fn) {
    dlclose(library);
    return nullptr;
  }

  g_api.library = library;
  g_api.create = create_fn;
  g_api.process = process_fn;
  g_api.destroy = destroy_fn;
  g_api.get_version = version_fn;
  g_api.loaded = true;
  return &g_api;
}

TenVadInstance* fromHandle(jlong handle) {
  return reinterpret_cast<TenVadInstance*>(static_cast<intptr_t>(handle));
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_com_aozora_audio_AozoraTenVad_nativeIsSupported(JNIEnv*, jclass) {
  try {
    return ensureApiLoaded() != nullptr ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_aozora_audio_AozoraTenVad_nativeGetVersion(JNIEnv* environment, jclass) {
  try {
    const TenVadApi* api = ensureApiLoaded();
    if (!api) return nullptr;
    const char* version = api->get_version();
    return environment->NewStringUTF(version ? version : "unknown");
  } catch (...) {
    return nullptr;
  }
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_aozora_audio_AozoraTenVad_nativeCreate(
    JNIEnv*, jclass, jint hopSize, jfloat threshold) {
  try {
    if (hopSize != 160 && hopSize != 256) return 0;
    if (!(threshold >= 0.0f && threshold <= 1.0f)) return 0;
    const TenVadApi* api = ensureApiLoaded();
    if (!api) return 0;
    TenVadHandle raw_handle = nullptr;
    const int status = api->create(&raw_handle, static_cast<size_t>(hopSize), threshold);
    if (status != 0 || !raw_handle) return 0;
    auto* instance = new TenVadInstance{raw_handle, static_cast<size_t>(hopSize)};
    return static_cast<jlong>(reinterpret_cast<intptr_t>(instance));
  } catch (...) {
    return 0;
  }
}

extern "C" JNIEXPORT jdouble JNICALL
Java_com_aozora_audio_AozoraTenVad_nativeProcess(
    JNIEnv* environment, jclass, jlong handle, jshortArray samples) {
  try {
    TenVadInstance* instance = fromHandle(handle);
    if (!instance || !instance->handle || !samples) return -1.0;
    const TenVadApi* api = ensureApiLoaded();
    if (!api) return -1.0;
    const jsize count = environment->GetArrayLength(samples);
    if (count < 0 || static_cast<size_t>(count) != instance->hop_size || count > 256) {
      return -1.0;
    }
    std::array<int16_t, 256> buffer{};
    environment->GetShortArrayRegion(samples, 0, count, reinterpret_cast<jshort*>(buffer.data()));
    if (environment->ExceptionCheck()) return -1.0;
    float probability = -1.0f;
    int flag = 0;
    const int status = api->process(
        instance->handle, buffer.data(), static_cast<size_t>(count), &probability, &flag);
    if (status != 0 || !(probability >= 0.0f && probability <= 1.0f)) {
      return -1.0;
    }
    return static_cast<jdouble>(probability);
  } catch (...) {
    return -1.0;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraTenVad_nativeDestroy(JNIEnv*, jclass, jlong handle) {
  try {
    TenVadInstance* instance = fromHandle(handle);
    if (!instance) return;
    if (instance->handle) {
      const TenVadApi* api = ensureApiLoaded();
      if (api) {
        api->destroy(&instance->handle);
      }
    }
    delete instance;
  } catch (...) {
    // Never let C++ exceptions cross JNI.
  }
}
