#include <android/native_window_jni.h>
#include <jni.h>
#include <cstdlib>
#include <string>

std::string run_triangle(void *window, unsigned w, unsigned h, int frames);

extern "C" JNIEXPORT jstring JNICALL
Java_dev_rinto02_dxvktest_MainActivity_run(JNIEnv *env, jobject, jobject surface, jstring dir) {
    const char *d = env->GetStringUTFChars(dir, nullptr);
    setenv("DXVK_WSI_DRIVER", "SDL3", 1);
    setenv("DXVK_LOG_PATH", d, 1);
    setenv("DXVK_TEST_LOG", (std::string(d) + "/steps.txt").c_str(), 1);
    env->ReleaseStringUTFChars(dir, d);
    ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
    std::string r = run_triangle(win, ANativeWindow_getWidth(win), ANativeWindow_getHeight(win), 300);
    ANativeWindow_release(win);
    return env->NewStringUTF(r.c_str());
}
