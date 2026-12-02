#include "android/package_info.h"
#include "android/jni_env.h"
#include "core/log.h"

namespace host {

std::string packageBuild(void* javaVm, void* activity) {
  if (!javaVm || !activity) return {};
  JniEnv e(javaVm); JNIEnv* env = e.env; if (!env) return {};
  jobject act = (jobject)activity; std::string out;
  jclass cls = env->GetObjectClass(act);
  jmethodID getPm = env->GetMethodID(cls, "getPackageManager", "()Landroid/content/pm/PackageManager;");
  jmethodID getName = env->GetMethodID(cls, "getPackageName", "()Ljava/lang/String;");
  jobject pm = getPm ? env->CallObjectMethod(act, getPm) : nullptr;
  jstring name = getName ? (jstring)env->CallObjectMethod(act, getName) : nullptr;
  if (pm && name && !env->ExceptionCheck()) {
    jclass pmCls = env->GetObjectClass(pm);
    jmethodID getInfo = env->GetMethodID(pmCls, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;");
    jobject info = getInfo ? env->CallObjectMethod(pm, getInfo, name, 0) : nullptr;
    if (info && !env->ExceptionCheck()) {
      jclass infoCls = env->GetObjectClass(info);
      jfieldID vc = env->GetFieldID(infoCls, "versionCode", "I"), lu = env->GetFieldID(infoCls, "lastUpdateTime", "J");
      if (vc && lu) out = std::to_string(env->GetIntField(info, vc)) + ":" + std::to_string((long long)env->GetLongField(info, lu));
      env->DeleteLocalRef(infoCls);
    }
    if (info) env->DeleteLocalRef(info);
    env->DeleteLocalRef(pmCls);
  }
  if (env->ExceptionCheck()) { env->ExceptionClear(); out.clear(); }
  if (pm) env->DeleteLocalRef(pm);
  if (name) env->DeleteLocalRef(name);
  env->DeleteLocalRef(cls);
  if (out.empty()) HOST_LOGW("package info unavailable: code caches keyed on the V8 build and the sources only");
  return out;
}

}  // namespace host
