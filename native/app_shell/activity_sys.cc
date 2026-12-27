#include "activity_sys.hh"

#include <jni.h>
#include <sys/stat.h>

#include <cerrno>
#include <cmath>
#include <cstdio>

#include "jni_util.hh"
#include "utf16_utf8.hh"

using vce::platform::jni::env_for;

namespace activity_sys {
namespace {

// Local references are bounded by a frame so no path here can leak one, whatever it returns early.
struct Frame {
    JNIEnv* e;
    bool ok;
    explicit Frame(JNIEnv* env) : e(env), ok(env && env->PushLocalFrame(64) == 0) {}
    ~Frame() { if (ok) e->PopLocalFrame(nullptr); }
};

// True when an exception was pending; clears it. A pending exception makes the NEXT JNI call abort.
bool bad(JNIEnv* e) {
    if (!e->ExceptionCheck()) return false;
    e->ExceptionClear();
    return true;
}

jstring to_j(JNIEnv* e, const std::string& s) {
    // Not NewStringUTF: it is modified UTF-8 and mangles anything outside the BMP.
    const std::vector<uint16_t> u = utf16::to_utf16(s);
    return e->NewString(reinterpret_cast<const jchar*>(u.data()), (jsize)u.size());
}

std::string from_j(JNIEnv* e, jstring s) {
    if (!s) return {};
    const jchar* u = e->GetStringChars(s, nullptr);
    const jsize n = e->GetStringLength(s);
    std::string out = utf16::to_utf8(reinterpret_cast<const uint16_t*>(u), (size_t)n);
    e->ReleaseStringChars(s, u);
    return out;
}

// Looks a method up on the object's runtime class. Returns null (exception cleared) when missing.
jmethodID method(JNIEnv* e, jobject o, const char* name, const char* sig) {
    jclass c = e->GetObjectClass(o);
    jmethodID m = e->GetMethodID(c, name, sig);
    if (!m) bad(e);
    return m;
}
jmethodID method(JNIEnv* e, jclass c, const char* name, const char* sig) {
    jmethodID m = e->GetMethodID(c, name, sig);
    if (!m) bad(e);
    return m;
}
jmethodID smethod(JNIEnv* e, jclass c, const char* name, const char* sig) {
    jmethodID m = e->GetStaticMethodID(c, name, sig);
    if (!m) bad(e);
    return m;
}
jclass find(JNIEnv* e, const char* name) {
    jclass c = e->FindClass(name);
    if (!c) bad(e);
    return c;
}

// The display the activity is on: Activity.getDisplay() from API 30, else the default display.
jobject display_of(JNIEnv* e, android_app* app) {
    jobject act = app->activity->clazz;
    if (app->activity->sdkVersion >= 30) {
        if (jmethodID m = method(e, act, "getDisplay", "()Landroid/view/Display;")) {
            jobject d = e->CallObjectMethod(act, m);
            if (!bad(e) && d) return d;
        }
    }
    jmethodID gs = method(e, act, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    if (!gs) return nullptr;
    jstring name = e->NewStringUTF("display");
    jobject dm = e->CallObjectMethod(act, gs, name);
    if (bad(e) || !dm) return nullptr;
    jmethodID gd = method(e, dm, "getDisplay", "(I)Landroid/view/Display;");
    if (!gd) return nullptr;
    jobject d = e->CallObjectMethod(dm, gd, (jint)0);
    return bad(e) ? nullptr : d;
}

jobject intent_uri(JNIEnv* e, android_app* app) {
    jobject act = app->activity->clazz;
    jmethodID gi = method(e, act, "getIntent", "()Landroid/content/Intent;");
    if (!gi) return nullptr;
    jobject intent = e->CallObjectMethod(act, gi);
    if (bad(e) || !intent) return nullptr;
    jmethodID gd = method(e, intent, "getData", "()Landroid/net/Uri;");
    if (!gd) return nullptr;
    jobject uri = e->CallObjectMethod(intent, gd);
    return bad(e) ? nullptr : uri;
}

jobject resolver(JNIEnv* e, android_app* app) {
    jobject act = app->activity->clazz;
    jmethodID m = method(e, act, "getContentResolver", "()Landroid/content/ContentResolver;");
    if (!m) return nullptr;
    jobject cr = e->CallObjectMethod(act, m);
    return bad(e) ? nullptr : cr;
}

bool mkdirs(const std::string& dir) {
    for (size_t i = 1; i <= dir.size(); ++i)
        if (i == dir.size() || dir[i] == '/') {
            const std::string p = dir.substr(0, i);
            if (mkdir(p.c_str(), 0775) != 0 && errno != EEXIST) return false;
        }
    return true;
}

}  // namespace

float display_dpi(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return 0.0f;
    jobject d = display_of(e, app);
    if (!d) return 0.0f;
    jclass mc = find(e, "android/util/DisplayMetrics");
    if (!mc) return 0.0f;
    jmethodID ctor = method(e, mc, "<init>", "()V");
    jmethodID get = method(e, d, "getMetrics", "(Landroid/util/DisplayMetrics;)V");
    jfieldID fx = e->GetFieldID(mc, "xdpi", "F");
    jfieldID fd = e->GetFieldID(mc, "densityDpi", "I");
    if (!ctor || !get || !fx || !fd) { bad(e); return 0.0f; }
    jobject dm = e->NewObject(mc, ctor);
    if (bad(e) || !dm) return 0.0f;
    e->CallVoidMethod(d, get, dm);
    if (bad(e)) return 0.0f;
    const float xdpi = e->GetFloatField(dm, fx);
    const int dens = e->GetIntField(dm, fd);
    if (xdpi > 40.0f && xdpi < 1200.0f) return xdpi;
    return dens > 0 ? (float)dens : 0.0f;
}

float display_hdr_headroom(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return 1.0f;
    jobject d = display_of(e, app);
    if (!d) return 1.0f;

    // API 34: the live ratio between HDR peak and SDR white, which follows the brightness slider.
    if (app->activity->sdkVersion >= 34) {
        jmethodID avail = method(e, d, "isHdrSdrRatioAvailable", "()Z");
        jmethodID ratio = method(e, d, "getHdrSdrRatio", "()F");
        if (avail && ratio) {
            const jboolean a = e->CallBooleanMethod(d, avail);
            if (!bad(e) && a) {
                const float r = e->CallFloatMethod(d, ratio);
                if (!bad(e) && !std::isnan(r)) return r > 1.0f ? r : 1.0f;
            }
        }
    }
    // Static fallback: the panel's desired peak over the 203 nit SDR reference white.
    jmethodID gc = method(e, d, "getHdrCapabilities", "()Landroid/view/Display$HdrCapabilities;");
    if (!gc) return 1.0f;
    jobject caps = e->CallObjectMethod(d, gc);
    if (bad(e) || !caps) return 1.0f;
    jmethodID gl = method(e, caps, "getDesiredMaxLuminance", "()F");
    if (!gl) return 1.0f;
    const float desired = e->CallFloatMethod(caps, gl);
    if (bad(e) || std::isnan(desired) || desired <= 0.0f) return 1.0f;
    const float h = desired / 203.0f;
    return h < 1.0f ? 1.0f : h;
}

std::string external_storage_root(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return {};
    jclass env = find(e, "android/os/Environment");
    if (!env) return {};
    jmethodID m = smethod(e, env, "getExternalStorageDirectory", "()Ljava/io/File;");
    if (!m) return {};
    jobject file = e->CallStaticObjectMethod(env, m);
    if (bad(e) || !file) return {};
    jmethodID p = method(e, file, "getAbsolutePath", "()Ljava/lang/String;");
    if (!p) return {};
    jstring s = (jstring)e->CallObjectMethod(file, p);
    return bad(e) ? std::string() : from_j(e, s);
}

void set_clipboard(android_app* app, const std::string& utf8) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return;
    jobject act = app->activity->clazz;
    jmethodID gs = method(e, act, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jclass cd = find(e, "android/content/ClipData");
    if (!gs || !cd) return;
    jobject cm = e->CallObjectMethod(act, gs, e->NewStringUTF("clipboard"));
    if (bad(e) || !cm) return;
    jmethodID np = smethod(e, cd, "newPlainText",
        "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;");
    jmethodID set = method(e, cm, "setPrimaryClip", "(Landroid/content/ClipData;)V");
    if (!np || !set) return;
    jobject clip = e->CallStaticObjectMethod(cd, np, e->NewStringUTF("text"), to_j(e, utf8));
    if (bad(e) || !clip) return;
    e->CallVoidMethod(cm, set, clip);
    bad(e);
}

std::string get_clipboard(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return {};
    jobject act = app->activity->clazz;
    jmethodID gs = method(e, act, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    if (!gs) return {};
    jobject cm = e->CallObjectMethod(act, gs, e->NewStringUTF("clipboard"));
    if (bad(e) || !cm) return {};
    jmethodID gp = method(e, cm, "getPrimaryClip", "()Landroid/content/ClipData;");
    if (!gp) return {};
    jobject clip = e->CallObjectMethod(cm, gp);
    if (bad(e) || !clip) return {};
    jmethodID cnt = method(e, clip, "getItemCount", "()I");
    jmethodID at = method(e, clip, "getItemAt", "(I)Landroid/content/ClipData$Item;");
    if (!cnt || !at) return {};
    const jint n = e->CallIntMethod(clip, cnt);
    if (bad(e) || n == 0) return {};
    jobject item = e->CallObjectMethod(clip, at, (jint)0);
    if (bad(e) || !item) return {};
    jmethodID ct = method(e, item, "coerceToText", "(Landroid/content/Context;)Ljava/lang/CharSequence;");
    if (!ct) return {};
    jobject cs = e->CallObjectMethod(item, ct, act);
    if (bad(e) || !cs) return {};
    jmethodID ts = method(e, cs, "toString", "()Ljava/lang/String;");
    if (!ts) return {};
    jstring s = (jstring)e->CallObjectMethod(cs, ts);
    return bad(e) ? std::string() : from_j(e, s);
}

bool open_url(android_app* app, const std::string& url) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return false;
    jclass uc = find(e, "android/net/Uri");
    jclass ic = find(e, "android/content/Intent");
    if (!uc || !ic) return false;
    jmethodID parse = smethod(e, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
    jmethodID ctor = method(e, ic, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V");
    if (!parse || !ctor) return false;
    jobject uri = e->CallStaticObjectMethod(uc, parse, to_j(e, url));
    if (bad(e) || !uri) return false;
    jobject intent = e->NewObject(ic, ctor, e->NewStringUTF("android.intent.action.VIEW"), uri);
    if (bad(e) || !intent) return false;
    jobject act = app->activity->clazz;
    jmethodID sa = method(e, act, "startActivity", "(Landroid/content/Intent;)V");
    if (!sa) return false;
    e->CallVoidMethod(act, sa, intent);
    return !bad(e);      // ActivityNotFoundException lands here: no handler for the link
}

std::string publish_image(android_app* app, const std::string& name, const std::string& mimeIn,
                          const std::string& dirIn, const uint8_t* data, size_t bytes) {
    if (name.empty() || !data || bytes == 0) return {};
    const std::string mime = mimeIn.empty() ? "image/png" : mimeIn;
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return {};

    if (app->activity->sdkVersion < 29) {
        // Before scoped storage the file goes straight into Pictures/ and the media scanner is told.
        const std::string root = external_storage_root(app);
        if (root.empty()) return {};
        const std::string dir = root + "/Pictures" + (dirIn.empty() ? "" : "/" + dirIn);
        if (!mkdirs(dir)) return {};
        const std::string path = dir + "/" + name;
        FILE* fp = fopen(path.c_str(), "wb");
        if (!fp) return {};
        const bool wrote = fwrite(data, 1, bytes, fp) == bytes;
        if (fclose(fp) != 0 || !wrote) return {};
        if (jclass msc = find(e, "android/media/MediaScannerConnection")) {
            if (jmethodID scan = smethod(e, msc, "scanFile",
                    "(Landroid/content/Context;[Ljava/lang/String;[Ljava/lang/String;"
                    "Landroid/media/MediaScannerConnection$OnScanCompletedListener;)V")) {
                jclass sc = find(e, "java/lang/String");
                jobjectArray paths = e->NewObjectArray(1, sc, to_j(e, path));
                jobjectArray mimes = e->NewObjectArray(1, sc, to_j(e, mime));
                e->CallStaticVoidMethod(msc, scan, app->activity->clazz, paths, mimes, (jobject) nullptr);
                bad(e);
            }
        }
        return "file://" + path;
    }

    jobject cr = resolver(e, app);
    jclass cvc = find(e, "android/content/ContentValues");
    jclass ic = find(e, "java/lang/Integer");
    jclass mc = find(e, "android/provider/MediaStore$Images$Media");
    if (!cr || !cvc || !ic || !mc) return {};
    jmethodID cvNew = method(e, cvc, "<init>", "()V");
    jmethodID putS = method(e, cvc, "put", "(Ljava/lang/String;Ljava/lang/String;)V");
    jmethodID putI = method(e, cvc, "put", "(Ljava/lang/String;Ljava/lang/Integer;)V");
    jmethodID clr = method(e, cvc, "clear", "()V");
    jmethodID intOf = smethod(e, ic, "valueOf", "(I)Ljava/lang/Integer;");
    jfieldID fUri = e->GetStaticFieldID(mc, "EXTERNAL_CONTENT_URI", "Landroid/net/Uri;");
    if (!cvNew || !putS || !putI || !clr || !intOf || !fUri) { bad(e); return {}; }
    jobject base = e->GetStaticObjectField(mc, fUri);
    jobject vals = e->NewObject(cvc, cvNew);
    if (bad(e) || !base || !vals) return {};

    const std::string rel = dirIn.empty() ? "Pictures" : "Pictures/" + dirIn;
    auto putStr = [&](const char* k, const std::string& v) { e->CallVoidMethod(vals, putS, e->NewStringUTF(k), to_j(e, v)); };
    auto putInt = [&](const char* k, int v) {
        e->CallVoidMethod(vals, putI, e->NewStringUTF(k), e->CallStaticObjectMethod(ic, intOf, (jint)v));
    };
    putStr("_display_name", name);
    putStr("mime_type", mime);
    putStr("relative_path", rel);
    putInt("is_pending", 1);
    if (bad(e)) return {};

    jmethodID ins = method(e, cr, "insert", "(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;");
    jmethodID del = method(e, cr, "delete", "(Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I");
    jmethodID upd = method(e, cr, "update",
        "(Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I");
    jmethodID oos = method(e, cr, "openOutputStream", "(Landroid/net/Uri;)Ljava/io/OutputStream;");
    if (!ins || !del || !upd || !oos) return {};
    jobject uri = e->CallObjectMethod(cr, ins, base, vals);
    if (bad(e) || !uri) return {};

    bool ok = false;
    do {
        jobject out = e->CallObjectMethod(cr, oos, uri);
        if (bad(e) || !out) break;
        jmethodID wr = method(e, out, "write", "([B)V");
        jmethodID cl = method(e, out, "close", "()V");
        jbyteArray arr = e->NewByteArray((jsize)bytes);
        if (!wr || !cl || !arr) { bad(e); break; }
        e->SetByteArrayRegion(arr, 0, (jsize)bytes, reinterpret_cast<const jbyte*>(data));
        e->CallVoidMethod(out, wr, arr);
        const bool wbad = bad(e);
        e->CallVoidMethod(out, cl);
        if (bad(e) || wbad) break;
        e->CallVoidMethod(vals, clr);
        putInt("is_pending", 0);
        e->CallIntMethod(cr, upd, uri, vals, (jstring) nullptr, (jobjectArray) nullptr);
        ok = !bad(e);
    } while (false);

    if (!ok) {                       // do not leave a half-written pending row behind
        e->CallIntMethod(cr, del, uri, (jstring) nullptr, (jobjectArray) nullptr);
        bad(e);
        return {};
    }
    jmethodID ts = method(e, uri, "toString", "()Ljava/lang/String;");
    if (!ts) return {};
    jstring s = (jstring)e->CallObjectMethod(uri, ts);
    return bad(e) ? std::string() : from_j(e, s);
}

std::vector<uint8_t> read_intent_data(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return {};
    jobject uri = intent_uri(e, app);
    jobject cr = resolver(e, app);
    if (!uri || !cr) return {};
    jmethodID ois = method(e, cr, "openInputStream", "(Landroid/net/Uri;)Ljava/io/InputStream;");
    if (!ois) return {};
    jobject in = e->CallObjectMethod(cr, ois, uri);
    if (bad(e) || !in) return {};
    jmethodID rd = method(e, in, "read", "([B)I");
    jmethodID cl = method(e, in, "close", "()V");
    jbyteArray buf = e->NewByteArray(1 << 16);
    if (!rd || !cl || !buf) { bad(e); return {}; }
    std::vector<uint8_t> out;
    bool ok = true;
    for (;;) {
        const jint n = e->CallIntMethod(in, rd, buf);
        if (bad(e)) { ok = false; break; }
        if (n <= 0) break;
        const size_t at = out.size();
        out.resize(at + (size_t)n);
        e->GetByteArrayRegion(buf, 0, n, reinterpret_cast<jbyte*>(out.data() + at));
    }
    e->CallVoidMethod(in, cl);
    bad(e);
    if (!ok) out.clear();
    return out;
}

int open_intent_fd(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return -1;
    jobject uri = intent_uri(e, app);
    jobject cr = resolver(e, app);
    if (!uri || !cr) return -1;
    jmethodID ofd = method(e, cr, "openFileDescriptor",
        "(Landroid/net/Uri;Ljava/lang/String;)Landroid/os/ParcelFileDescriptor;");
    if (!ofd) return -1;
    jobject pfd = e->CallObjectMethod(cr, ofd, uri, e->NewStringUTF("r"));
    if (bad(e) || !pfd) return -1;
    jmethodID det = method(e, pfd, "detachFd", "()I");
    if (!det) return -1;
    const jint fd = e->CallIntMethod(pfd, det);
    return bad(e) ? -1 : (int)fd;
}

std::string intent_file_path(android_app* app) {
    JNIEnv* e = env_for(app);
    Frame f(e);
    if (!f.ok) return {};
    jobject uri = intent_uri(e, app);
    if (!uri) return {};
    jmethodID sch = method(e, uri, "getScheme", "()Ljava/lang/String;");
    jmethodID path = method(e, uri, "getPath", "()Ljava/lang/String;");
    if (!sch || !path) return {};
    jstring s = (jstring)e->CallObjectMethod(uri, sch);
    if (bad(e) || from_j(e, s) != "file") return {};
    jstring p = (jstring)e->CallObjectMethod(uri, path);
    return bad(e) ? std::string() : from_j(e, p);
}

}  // namespace activity_sys
