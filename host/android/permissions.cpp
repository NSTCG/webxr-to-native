#include "android/permissions.h"
#include "core/log.h"
#include "android/jni_env.h"

namespace host {
using Env = JniEnv;

bool hasPermission(void* javaVm, void* activity, const char* name) {
  if (!javaVm || !activity) return false;
  Env e(javaVm); if (!e.env) return false;
  jobject act = (jobject)activity; jclass cls = e.env->GetObjectClass(act);
  jmethodID m = e.env->GetMethodID(cls, "checkSelfPermission", "(Ljava/lang/String;)I");
  if (!m) { e.env->ExceptionClear(); return false; }
  jstring js = e.env->NewStringUTF(name);
  jint r = e.env->CallIntMethod(act, m, js);
  if (e.env->ExceptionCheck()) { e.env->ExceptionClear(); r = -1; }
  e.env->DeleteLocalRef(js); e.env->DeleteLocalRef(cls);
  return r == 0;  // PackageManager.PERMISSION_GRANTED
}

void requestPermission(void* javaVm, void* activity, const char* name) { requestPermissions(javaVm, activity, {name}); }

void requestPermissions(void* javaVm, void* activity, const std::vector<std::string>& names) {
  if (!javaVm || !activity || names.empty()) return;
  Env e(javaVm); if (!e.env) return;
  jobject act = (jobject)activity; jclass cls = e.env->GetObjectClass(act);
  jmethodID m = e.env->GetMethodID(cls, "requestPermissions", "([Ljava/lang/String;I)V");
  if (!m) { e.env->ExceptionClear(); return; }
  jclass str = e.env->FindClass("java/lang/String");
  jobjectArray arr = e.env->NewObjectArray((jsize)names.size(), str, nullptr);
  std::string all;
  for (size_t i = 0; i < names.size(); i++) {
    jstring js = e.env->NewStringUTF(names[i].c_str()); e.env->SetObjectArrayElement(arr, (jsize)i, js); e.env->DeleteLocalRef(js);
    if (i) all += ", "; all += names[i];
  }
  e.env->CallVoidMethod(act, m, arr, 1);
  if (e.env->ExceptionCheck()) { e.env->ExceptionClear(); HOST_LOGW("requestPermissions(%s) threw", all.c_str()); } else HOST_LOGI("requested permission %s", all.c_str());
  e.env->DeleteLocalRef(arr); e.env->DeleteLocalRef(str); e.env->DeleteLocalRef(cls);
}
}  // namespace host
