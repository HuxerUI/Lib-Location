#include "../../../../../src/platform_backend.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include <huxerui/android/jni.h>
#include <huxerui/android/platform_registry.h>

namespace huxerui::location::detail {
namespace {

using android::LocalRef;
using Code = LocationErrorCode;

constexpr char bridge_class_name[] = "org.huxerui.lib.location.LocationBridge";

enum BridgeAvailability : jint {
  AvailAvailable = 0,
  AvailServiceDisabled = 1,
  AvailUnavailable = 2,
};

enum BridgeAccess : jint {
  AccessGrantedPrecise = 0,
  AccessGrantedApproximate = 1,
  AccessNotDetermined = 2,
  AccessDenied = 3,
};

enum BridgeError : jint {
  ErrOk = 0,
  ErrServiceDisabled = 1,
  ErrUnavailable = 2,
  ErrPermissionRequired = 3,
  ErrPermissionDenied = 4,
  ErrConfigMissing = 5,
  ErrTimeout = 6,
  ErrStartFailed = 7,
  ErrReadFailed = 8,
};

LocationError MapBridgeError(jint code, std::string message) {
  switch (code) {
    case ErrServiceDisabled: return Error(Code::ServiceDisabled, std::move(message));
    case ErrUnavailable: return Error(Code::Unavailable, std::move(message));
    case ErrPermissionRequired: return Error(Code::PermissionRequired, std::move(message));
    case ErrPermissionDenied: return Error(Code::PermissionDenied, std::move(message));
    case ErrConfigMissing: return Error(Code::ConfigurationMissing, std::move(message));
    case ErrTimeout: return Error(Code::Timeout, std::move(message));
    case ErrStartFailed: return Error(Code::StartFailed, std::move(message));
    case ErrReadFailed:
    default:
      return Error(Code::ReadFailed, std::move(message));
  }
}

class JniAttachment final {
public:
  explicit JniAttachment(JavaVM* vm) : vm_(vm) {
    if (!vm_) return;
    const jint status = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
      detach_ = vm_->AttachCurrentThread(&env_, nullptr) == JNI_OK;
    }
  }

  ~JniAttachment() {
    if (detach_ && vm_) vm_->DetachCurrentThread();
  }

  JNIEnv* Get() const noexcept { return env_; }

private:
  JavaVM* vm_ = nullptr;
  JNIEnv* env_ = nullptr;
  bool detach_ = false;
};

bool ClearException(JNIEnv* env) {
  if (!env || !env->ExceptionCheck()) return false;
  env->ExceptionClear();
  return true;
}

void RequireJni(JNIEnv* env, bool condition, const char* message) {
  if (ClearException(env) || !condition) throw std::runtime_error(message);
}

LocationFix BuildFix(
    jdouble lat, jdouble lon,
    jboolean has_hacc, jdouble hacc,
    jboolean has_alt, jdouble alt,
    jboolean has_vacc, jdouble vacc,
    jboolean has_speed, jdouble speed,
    jboolean has_speed_acc, jdouble speed_acc,
    jboolean has_course, jdouble course,
    jboolean has_course_acc, jdouble course_acc,
    jlong time_ms, jboolean precise, jboolean has_mock, jboolean is_mock) {
  LocationFix fix;
  fix.coordinate = {lat, lon};
  if (has_hacc) fix.horizontal_accuracy_metres = hacc;
  if (has_alt) {
    fix.altitude_metres = alt;
    fix.altitude_reference = AltitudeReference::Wgs84Ellipsoid;
  }
  if (has_vacc) fix.vertical_accuracy_metres = vacc;
  if (has_speed) fix.speed_mps = speed;
  if (has_speed_acc) fix.speed_accuracy_mps = speed_acc;
  if (has_course) fix.course_degrees = course;
  if (has_course_acc) fix.course_accuracy_degrees = course_acc;
  if (time_ms > 0) {
    fix.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(time_ms));
  }
  fix.observed_at = std::chrono::steady_clock::now();
  fix.accuracy_level = precise ? LocationAccuracyLevel::Precise : LocationAccuracyLevel::Approximate;
  if (has_mock) fix.is_mock = (is_mock == JNI_TRUE);
  return fix;
}

class AndroidBackend;

std::mutex registry_mutex;
std::map<jlong, std::weak_ptr<AndroidBackend>> backend_registry;
std::atomic<jlong> next_backend_handle{1};

std::shared_ptr<AndroidBackend> LookupBackend(jlong handle) {
  std::lock_guard lock(registry_mutex);
  const auto found = backend_registry.find(handle);
  return found == backend_registry.end() ? nullptr : found->second.lock();
}

LocalRef<jclass> LoadBridgeClass(JNIEnv* env, jobject context) {
  LocalRef<jclass> context_cls(env, env->GetObjectClass(context));
  const auto get_loader = env->GetMethodID(context_cls.Get(), "getClassLoader", "()Ljava/lang/ClassLoader;");
  RequireJni(env, get_loader != nullptr, "Could not locate Context.getClassLoader.");
  LocalRef<jobject> loader(env, env->CallObjectMethod(context, get_loader));
  RequireJni(env, static_cast<bool>(loader), "Could not obtain application ClassLoader.");
  LocalRef<jclass> loader_cls(env, env->GetObjectClass(loader.Get()));
  const auto load_class = env->GetMethodID(loader_cls.Get(), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
  RequireJni(env, load_class != nullptr, "Could not locate ClassLoader.loadClass.");
  auto name = android::Utf8ToJavaString(env, bridge_class_name);
  LocalRef<jclass> bridge(env, static_cast<jclass>(env->CallObjectMethod(loader.Get(), load_class, name.Get())));
  RequireJni(env, static_cast<bool>(bridge), "Lib-Location Android package is missing LocationBridge.");
  return bridge;
}

void RegisterBridgeNatives(JNIEnv* env, jclass bridge_class);

class AndroidBackend final : public PlatformBackend, public std::enable_shared_from_this<AndroidBackend> {
public:
  AndroidBackend(JavaVM* vm, jlong handle, jobject bridge_global,
                 jmethodID query_caps, jmethodID req_last_known,
                 jmethodID req_current, jmethodID start_updates,
                 jmethodID cancel_op, jmethodID close_bridge)
      : vm_(vm),
        handle_(handle),
        bridge_(bridge_global),
        query_caps_(query_caps),
        req_last_known_(req_last_known),
        req_current_(req_current),
        start_updates_(start_updates),
        cancel_op_(cancel_op),
        close_bridge_(close_bridge) {}

  ~AndroidBackend() override {
    {
      std::lock_guard lock(registry_mutex);
      backend_registry.erase(handle_);
    }
    const JniAttachment attached(vm_);
    if (auto* env = attached.Get()) {
      if (bridge_ && close_bridge_) {
        env->CallVoidMethod(bridge_, close_bridge_);
        ClearException(env);
      }
      if (bridge_) {
        env->DeleteGlobalRef(bridge_);
      }
    }
  }

  LocationResult<LocationCapabilities> QueryCapabilities() override {
    const JniAttachment attached(vm_);
    auto* env = attached.Get();
    if (!env) return LocationResult<LocationCapabilities>::Failure(Error(Code::QueryFailed));

    LocalRef<jintArray> array(env, static_cast<jintArray>(env->CallObjectMethod(bridge_, query_caps_)));
    if (ClearException(env) || !array || env->GetArrayLength(array.Get()) < 2) {
      return LocationResult<LocationCapabilities>::Failure(Error(Code::QueryFailed));
    }

    jint values[2]{};
    env->GetIntArrayRegion(array.Get(), 0, 2, values);

    LocationCapabilities caps;
    caps.supports_last_known = true;
    caps.supports_background = true;
    caps.supports_precise_toggle = true;
    switch (values[0]) {
      case AvailAvailable: caps.availability = LocationAvailability::Available; break;
      case AvailServiceDisabled: caps.availability = LocationAvailability::ServiceDisabled; break;
      default: caps.availability = LocationAvailability::Unavailable; break;
    }
    switch (values[1]) {
      case AccessGrantedPrecise: caps.access = LocationAccess::GrantedPrecise; break;
      case AccessGrantedApproximate: caps.access = LocationAccess::GrantedApproximate; break;
      case AccessNotDetermined: caps.access = LocationAccess::NotDetermined; break;
      default: caps.access = LocationAccess::Denied; break;
    }
    return LocationResult<LocationCapabilities>::Success(caps);
  }

  StopAcquisition RequestLastKnown(
      std::function<void(LocationResult<std::optional<LocationFix>>)> completion) override {
    const auto id = next_op_id_++;
    {
      std::lock_guard lock(callbacks_mutex_);
      last_known_callbacks_[id] = std::move(completion);
    }

    const JniAttachment attached(vm_);
    if (auto* env = attached.Get()) {
      env->CallVoidMethod(bridge_, req_last_known_, id);
      if (ClearException(env)) {
        CompleteLastKnownError(id, ErrReadFailed, "Android LocationBridge.requestLastKnown threw an exception.");
        return {};
      }
    } else {
      CompleteLastKnownError(id, ErrReadFailed, "Could not attach JNIEnv.");
      return {};
    }

    auto weak = weak_from_this();
    return [weak, id] {
      if (auto self = weak.lock()) {
        {
          std::lock_guard lock(self->callbacks_mutex_);
          self->last_known_callbacks_.erase(id);
        }
        self->CancelBridgeOp(id);
      }
    };
  }

  StopAcquisition RequestCurrent(
      const CurrentLocationOptions& options,
      std::function<void(LocationResult<LocationFix>)> completion) override {
    const auto id = next_op_id_++;
    {
      std::lock_guard lock(callbacks_mutex_);
      current_callbacks_[id] = std::move(completion);
    }

    const JniAttachment attached(vm_);
    if (auto* env = attached.Get()) {
      env->CallVoidMethod(
          bridge_,
          req_current_,
          id,
          static_cast<jint>(options.accuracy),
          static_cast<jlong>(options.max_age.count()),
          static_cast<jlong>(options.timeout.count()),
          static_cast<jboolean>(options.require_precise ? JNI_TRUE : JNI_FALSE));
      if (ClearException(env)) {
        CompleteCurrentError(id, ErrStartFailed, "Android LocationBridge.requestCurrent threw an exception.");
        return {};
      }
    } else {
      CompleteCurrentError(id, ErrStartFailed, "Could not attach JNIEnv.");
      return {};
    }

    auto weak = weak_from_this();
    return [weak, id] {
      if (auto self = weak.lock()) {
        {
          std::lock_guard lock(self->callbacks_mutex_);
          self->current_callbacks_.erase(id);
        }
        self->CancelBridgeOp(id);
      }
    };
  }

  LocationResult<StopAcquisition> StartUpdates(const StreamConfig& config, LocationCallback receiver) override {
    const auto id = next_op_id_++;
    {
      std::lock_guard lock(callbacks_mutex_);
      stream_callbacks_[id] = std::move(receiver);
    }

    const JniAttachment attached(vm_);
    auto* env = attached.Get();
    if (!env) {
      std::lock_guard lock(callbacks_mutex_);
      stream_callbacks_.erase(id);
      return LocationResult<StopAcquisition>::Failure(Error(Code::StartFailed));
    }

    const jint status = env->CallIntMethod(
        bridge_,
        start_updates_,
        id,
        static_cast<jint>(config.accuracy),
        static_cast<jlong>(config.min_interval.count()),
        static_cast<jdouble>(config.min_distance_metres),
        static_cast<jboolean>(config.allow_background ? JNI_TRUE : JNI_FALSE));
    if (ClearException(env) || status != ErrOk) {
      std::lock_guard lock(callbacks_mutex_);
      stream_callbacks_.erase(id);
      return LocationResult<StopAcquisition>::Failure(
          MapBridgeError(status == ErrOk ? ErrStartFailed : status, {}));
    }

    auto weak = weak_from_this();
    return LocationResult<StopAcquisition>::Success([weak, id] {
      if (auto self = weak.lock()) {
        {
          std::lock_guard lock(self->callbacks_mutex_);
          self->stream_callbacks_.erase(id);
        }
        self->CancelBridgeOp(id);
      }
    });
  }

  void CompleteLastKnownFix(jlong id, std::optional<LocationFix> fix) {
    std::function<void(LocationResult<std::optional<LocationFix>>)> cb;
    {
      std::lock_guard lock(callbacks_mutex_);
      const auto found = last_known_callbacks_.find(id);
      if (found == last_known_callbacks_.end()) return;
      cb = std::move(found->second);
      last_known_callbacks_.erase(found);
    }
    cb(LocationResult<std::optional<LocationFix>>::Success(std::move(fix)));
  }

  void CompleteLastKnownError(jlong id, jint code, std::string message) {
    std::function<void(LocationResult<std::optional<LocationFix>>)> cb;
    {
      std::lock_guard lock(callbacks_mutex_);
      const auto found = last_known_callbacks_.find(id);
      if (found == last_known_callbacks_.end()) return;
      cb = std::move(found->second);
      last_known_callbacks_.erase(found);
    }
    cb(LocationResult<std::optional<LocationFix>>::Failure(MapBridgeError(code, std::move(message))));
  }

  void CompleteCurrentFix(jlong id, LocationFix fix) {
    std::function<void(LocationResult<LocationFix>)> cb;
    {
      std::lock_guard lock(callbacks_mutex_);
      const auto found = current_callbacks_.find(id);
      if (found == current_callbacks_.end()) return;
      cb = std::move(found->second);
      current_callbacks_.erase(found);
    }
    cb(LocationResult<LocationFix>::Success(std::move(fix)));
  }

  void CompleteCurrentError(jlong id, jint code, std::string message) {
    std::function<void(LocationResult<LocationFix>)> cb;
    {
      std::lock_guard lock(callbacks_mutex_);
      const auto found = current_callbacks_.find(id);
      if (found == current_callbacks_.end()) return;
      cb = std::move(found->second);
      current_callbacks_.erase(found);
    }
    cb(LocationResult<LocationFix>::Failure(MapBridgeError(code, std::move(message))));
  }

  void EmitStreamFix(jlong id, LocationFix fix) {
    LocationCallback cb;
    {
      std::lock_guard lock(callbacks_mutex_);
      const auto found = stream_callbacks_.find(id);
      if (found == stream_callbacks_.end()) return;
      cb = found->second;
    }
    cb(LocationResult<LocationFix>::Success(std::move(fix)));
  }

  void EmitStreamError(jlong id, jint code, std::string message) {
    LocationCallback cb;
    {
      std::lock_guard lock(callbacks_mutex_);
      const auto found = stream_callbacks_.find(id);
      if (found == stream_callbacks_.end()) return;
      cb = std::move(found->second);
      stream_callbacks_.erase(found);
    }
    cb(LocationResult<LocationFix>::Failure(MapBridgeError(code, std::move(message))));
  }

private:
  void CancelBridgeOp(jlong id) {
    const JniAttachment attached(vm_);
    if (auto* env = attached.Get()) {
      env->CallVoidMethod(bridge_, cancel_op_, id);
      ClearException(env);
    }
  }

  JavaVM* vm_ = nullptr;
  jlong handle_ = 0;
  jobject bridge_ = nullptr;
  jmethodID query_caps_ = nullptr;
  jmethodID req_last_known_ = nullptr;
  jmethodID req_current_ = nullptr;
  jmethodID start_updates_ = nullptr;
  jmethodID cancel_op_ = nullptr;
  jmethodID close_bridge_ = nullptr;

  std::mutex callbacks_mutex_;
  std::atomic<jlong> next_op_id_{1};
  std::map<jlong, std::function<void(LocationResult<std::optional<LocationFix>>)>> last_known_callbacks_;
  std::map<jlong, std::function<void(LocationResult<LocationFix>)>> current_callbacks_;
  std::map<jlong, LocationCallback> stream_callbacks_;
};

void JNICALL NativeOnLastKnownFix(
    JNIEnv*, jobject, jlong handle, jlong request_id, jboolean has_value,
    jdouble lat, jdouble lon, jboolean has_hacc, jdouble hacc,
    jboolean has_alt, jdouble alt, jboolean has_vacc, jdouble vacc,
    jboolean has_speed, jdouble speed, jboolean has_speed_acc, jdouble speed_acc,
    jboolean has_course, jdouble course, jboolean has_course_acc, jdouble course_acc,
    jlong time_ms, jboolean precise, jboolean has_mock, jboolean is_mock) {
  if (auto backend = LookupBackend(handle)) {
    std::optional<LocationFix> fix;
    if (has_value == JNI_TRUE) {
      fix = BuildFix(lat, lon, has_hacc, hacc, has_alt, alt, has_vacc, vacc,
                     has_speed, speed, has_speed_acc, speed_acc,
                     has_course, course, has_course_acc, course_acc,
                     time_ms, precise, has_mock, is_mock);
    }
    backend->CompleteLastKnownFix(request_id, std::move(fix));
  }
}

void JNICALL NativeOnLastKnownError(JNIEnv* env, jobject, jlong handle, jlong request_id, jint code, jstring message) {
  if (auto backend = LookupBackend(handle)) {
    backend->CompleteLastKnownError(request_id, code, message ? android::JavaStringToUtf8(env, message) : std::string{});
  }
}

void JNICALL NativeOnCurrentFix(
    JNIEnv*, jobject, jlong handle, jlong request_id,
    jdouble lat, jdouble lon, jboolean has_hacc, jdouble hacc,
    jboolean has_alt, jdouble alt, jboolean has_vacc, jdouble vacc,
    jboolean has_speed, jdouble speed, jboolean has_speed_acc, jdouble speed_acc,
    jboolean has_course, jdouble course, jboolean has_course_acc, jdouble course_acc,
    jlong time_ms, jboolean precise, jboolean has_mock, jboolean is_mock) {
  if (auto backend = LookupBackend(handle)) {
    backend->CompleteCurrentFix(request_id,
                                BuildFix(lat, lon, has_hacc, hacc, has_alt, alt, has_vacc, vacc,
                                         has_speed, speed, has_speed_acc, speed_acc,
                                         has_course, course, has_course_acc, course_acc,
                                         time_ms, precise, has_mock, is_mock));
  }
}

void JNICALL NativeOnCurrentError(JNIEnv* env, jobject, jlong handle, jlong request_id, jint code, jstring message) {
  if (auto backend = LookupBackend(handle)) {
    backend->CompleteCurrentError(request_id, code, message ? android::JavaStringToUtf8(env, message) : std::string{});
  }
}

void JNICALL NativeOnStreamFix(
    JNIEnv*, jobject, jlong handle, jlong stream_id,
    jdouble lat, jdouble lon, jboolean has_hacc, jdouble hacc,
    jboolean has_alt, jdouble alt, jboolean has_vacc, jdouble vacc,
    jboolean has_speed, jdouble speed, jboolean has_speed_acc, jdouble speed_acc,
    jboolean has_course, jdouble course, jboolean has_course_acc, jdouble course_acc,
    jlong time_ms, jboolean precise, jboolean has_mock, jboolean is_mock) {
  if (auto backend = LookupBackend(handle)) {
    backend->EmitStreamFix(stream_id,
                           BuildFix(lat, lon, has_hacc, hacc, has_alt, alt, has_vacc, vacc,
                                    has_speed, speed, has_speed_acc, speed_acc,
                                    has_course, course, has_course_acc, course_acc,
                                    time_ms, precise, has_mock, is_mock));
  }
}

void JNICALL NativeOnStreamError(JNIEnv* env, jobject, jlong handle, jlong stream_id, jint code, jstring message) {
  if (auto backend = LookupBackend(handle)) {
    backend->EmitStreamError(stream_id, code, message ? android::JavaStringToUtf8(env, message) : std::string{});
  }
}

void RegisterBridgeNatives(JNIEnv* env, jclass bridge_class) {
  static const JNINativeMethod methods[] = {
      {"nativeOnLastKnownFix", "(JJZDDZDZDZDZDZDZDZDJZZZ)V", reinterpret_cast<void*>(&NativeOnLastKnownFix)},
      {"nativeOnLastKnownError", "(JJILjava/lang/String;)V", reinterpret_cast<void*>(&NativeOnLastKnownError)},
      {"nativeOnCurrentFix", "(JJDDZDZDZDZDZDZDZDJZZZ)V", reinterpret_cast<void*>(&NativeOnCurrentFix)},
      {"nativeOnCurrentError", "(JJILjava/lang/String;)V", reinterpret_cast<void*>(&NativeOnCurrentError)},
      {"nativeOnStreamFix", "(JJDDZDZDZDZDZDZDZDJZZZ)V", reinterpret_cast<void*>(&NativeOnStreamFix)},
      {"nativeOnStreamError", "(JJILjava/lang/String;)V", reinterpret_cast<void*>(&NativeOnStreamError)},
  };
  RequireJni(env, env->RegisterNatives(bridge_class, methods, static_cast<jint>(std::size(methods))) == JNI_OK,
             "Could not register Android LocationBridge JNI callbacks.");
}

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime& runtime) {
  const auto platform = android::GetPlatformEnv(runtime);
  JNIEnv* env = platform.jni;
  JavaVM* vm = nullptr;
  RequireJni(env, env && env->GetJavaVM(&vm) == JNI_OK && vm != nullptr, "Could not obtain Android JavaVM.");

  auto bridge_class = LoadBridgeClass(env, platform.context);
  RegisterBridgeNatives(env, bridge_class.Get());

  const auto ctor = env->GetMethodID(bridge_class.Get(), "<init>", "(Landroid/content/Context;J)V");
  const auto query_caps = env->GetMethodID(bridge_class.Get(), "queryCapabilities", "()[I");
  const auto req_last_known = env->GetMethodID(bridge_class.Get(), "requestLastKnown", "(J)V");
  const auto req_current = env->GetMethodID(bridge_class.Get(), "requestCurrent", "(JIJJZ)V");
  const auto start_updates = env->GetMethodID(bridge_class.Get(), "startUpdates", "(JIJDZ)I");
  const auto cancel_op = env->GetMethodID(bridge_class.Get(), "cancel", "(J)V");
  const auto close_bridge = env->GetMethodID(bridge_class.Get(), "close", "()V");
  RequireJni(env,
             ctor && query_caps && req_last_known && req_current && start_updates && cancel_op && close_bridge,
             "Android LocationBridge methods do not match JNI expectations.");

  const jlong handle = next_backend_handle++;
  LocalRef<jobject> local_bridge(env, env->NewObject(bridge_class.Get(), ctor, platform.context, handle));
  RequireJni(env, static_cast<bool>(local_bridge), "Could not instantiate Android LocationBridge.");
  jobject global_bridge = env->NewGlobalRef(local_bridge.Get());
  RequireJni(env, global_bridge != nullptr, "Could not retain Android LocationBridge global reference.");

  auto backend = std::make_shared<AndroidBackend>(
      vm, handle, global_bridge, query_caps, req_last_known, req_current, start_updates, cancel_op, close_bridge);
  {
    std::lock_guard lock(registry_mutex);
    backend_registry[handle] = backend;
  }
  return backend;
}

} // namespace huxerui::location::detail
