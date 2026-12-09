/* tests/mac64/rt: the Java test app's JNI library */
#include <jni.h>
#include <stdio.h>
JNIEXPORT jstring JNICALL Java_Hello_nat(JNIEnv *e, jclass c, jint k) {
    char b[64]; snprintf(b, sizeof b, "native says %d squared is %d", (int)k, (int)(k * k));
    return (*e)->NewStringUTF(e, b);
}
