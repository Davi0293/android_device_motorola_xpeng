// libxpfinish.so: the two steps of com.xpeng.camera.Finish that need native code. Pictures are NV21, w x h with even sides.
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NV21 0x802

// ArcSoft's portrait blur (libarcsoft_scbokeh_image.so, in RedMagic's camera app). The app's own way in, ArcsoftSingleBokeh, always blurs
// with full strength; the layout of these three is from there.
typedef struct {
    uint32_t format;
    int32_t width, height;
    uint8_t *plane[4];
    int32_t pitch[4];
} Picture;

typedef struct {
    int32_t focus_x, focus_y;       // -1: by itself
    int32_t without_faces;
    int32_t *faces;                 // left, top, right, bottom
    int32_t *turns;                 // 1: upright
    int32_t count;
} Focus;

typedef int (*Init)(void **, int, int);
typedef int (*Process)(void *, Picture *, Focus *, int *, Picture *);
typedef int (*Uninit)(void **);

static Picture picture(uint8_t *p, int w, int h) {
    return (Picture){.format = NV21, .width = w, .height = h, .plane = {p, p + (size_t)w * h}, .pitch = {w, w}};
}

JNIEXPORT jint JNICALL Java_com_xpeng_camera_Finish_blur(JNIEnv *env, jclass c, jbyteArray yuv, jint w, jint h, jint strength, jintArray face) {
    (void)c;
    static void *lib;       // called from one thread only
    if (!lib) lib = dlopen("libarcsoft_scbokeh_image.so", RTLD_NOW);
    if (!lib) {
        __android_log_print(ANDROID_LOG_WARN, "XpengCamera", "blur: %s", dlerror());
        return -1;
    }
    Init init = (Init)dlsym(lib, "ARC_SCBHI_Init");
    Process process = (Process)dlsym(lib, "ARC_SCBHI_Process");
    Uninit uninit = (Uninit)dlsym(lib, "ARC_SCBHI_Uninit");
    size_t size = (size_t)w * h * 3 / 2;
    uint8_t *out = malloc(size);
    void *engine = NULL;
    if (!init || !process || !uninit || !out) {
        free(out);
        return -2;
    }
    int32_t f[4], turn = 1;
    Focus focus = {.focus_x = -1, .focus_y = -1, .without_faces = 1};
    if (face) {
        (*env)->GetIntArrayRegion(env, face, 0, 4, f);
        focus = (Focus){.focus_x = (f[0] + f[2]) / 2, .focus_y = (f[1] + f[3]) / 2, .faces = f, .turns = &turn, .count = 1};
    }
    int result = init(&engine, 0, 3);
    if (!result) {
        jbyte *in = (*env)->GetByteArrayElements(env, yuv, NULL);
        Picture from = picture((uint8_t *)in, w, h), to = picture(out, w, h);
        result = process(engine, &from, &focus, &strength, &to);
        if (!result) memcpy(in, out, size);
        (*env)->ReleaseByteArrayElements(env, yuv, in, result ? JNI_ABORT : 0);
        uninit(&engine);
    }
    free(out);
    return result;
}

// Left and right, or for a picture stored lying on its side (upside) top and bottom, change places.
JNIEXPORT void JNICALL Java_com_xpeng_camera_Finish_mirror(JNIEnv *env, jclass c, jbyteArray yuv, jint w, jint h, jboolean upside) {
    (void)c;
    uint8_t *p = (*env)->GetPrimitiveArrayCritical(env, yuv, NULL);
    if (!p) return;
    uint16_t *uv = (uint16_t *)(p + (size_t)w * h);
    if (upside) {
        uint8_t *row = malloc(w);
        for (int part = 0; row && part < 2; part++) {
            uint8_t *a = part ? (uint8_t *)uv : p, *b = a + (size_t)w * ((part ? h / 2 : h) - 1);
            for (; a < b; a += w, b -= w) {
                memcpy(row, a, w);
                memcpy(a, b, w);
                memcpy(b, row, w);
            }
        }
        free(row);
    } else {
        for (int y = 0; y < h; y++) {
            for (uint8_t *a = p + (size_t)w * y, *b = a + w - 1; a < b; a++, b--) {
                uint8_t t = *a;
                *a = *b;
                *b = t;
            }
        }
        for (int y = 0; y < h / 2; y++) {
            for (uint16_t *a = uv + (size_t)w / 2 * y, *b = a + w / 2 - 1; a < b; a++, b--) {
                uint16_t t = *a;
                *a = *b;
                *b = t;
            }
        }
    }
    (*env)->ReleasePrimitiveArrayCritical(env, yuv, p, 0);
}
