#pragma once
// The installed APK's identity, for caches that must not outlive an update: "<versionCode>:<lastUpdateTime>" from the
// PackageManager (the install time changes on every reinstall, also of a build with the same versionCode). Empty when
// the system would not say.
#include <string>
namespace host {
std::string packageBuild(void* javaVm, void* activity);
}
