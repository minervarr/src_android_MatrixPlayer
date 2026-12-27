#pragma once
// Android system services that used to be Java methods on AppShellActivity, now plain JNI from C++.
//
// Why they moved: none of these needs to run on the UI thread or to live in a Java class; each is a
// short chain of framework calls. Keeping them in C++ leaves Java only for what Android forces onto a
// Java class (the soft keyboard, window flags on the UI thread, orientation).
//
// Every function takes the android_app of the calling (native) thread, returns a neutral value on any
// failure (empty string, -1, fallback) and never leaves a pending Java exception behind.
#include <android_native_app_glue.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace activity_sys {

float display_dpi(android_app* app);                 // 0 = unknown
float display_hdr_headroom(android_app* app);        // >= 1, 1 = SDR / unknown
std::string external_storage_root(android_app* app);   // Environment.getExternalStorageDirectory()

void set_clipboard(android_app* app, const std::string& utf8);
std::string get_clipboard(android_app* app);
bool open_url(android_app* app, const std::string& url);

// Same contract as activity::publish_image.
std::string publish_image(android_app* app, const std::string& display_name, const std::string& mime_type,
                          const std::string& relative_dir, const uint8_t* data, size_t bytes);

std::vector<uint8_t> read_intent_data(android_app* app);   // the bytes the activity was launched to open
int open_intent_fd(android_app* app);                      // detached fd, -1 = none; caller closes
std::string intent_file_path(android_app* app);            // path of a file: URI, "" for any other scheme

}  // namespace activity_sys
