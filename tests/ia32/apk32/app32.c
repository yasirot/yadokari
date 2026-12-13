/*
 * 試しのアプリ (tests/ia32/apk32) の 32 ビットの JNI ライブラリ。bionic の libc / liblog に直接リンクする
 * (glibc の crt と libc は使わない。errno のように glibc と bionic で名前の違うものは使わない)
 */
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int __android_log_print(int prio, const char *tag, const char *fmt, ...);

static __thread int tls_val = 7; /* bionic の TLS (%gs) */

static void *thr(void *arg)
{
	tls_val = 100;
	*(int *)arg = tls_val + 23;
	return NULL;
}

JNIEXPORT jstring JNICALL Java_org_yadokari_app32_Main_info(JNIEnv *env, jclass cls)
{
	(void)cls;
	char buf[256];
	int r = 0;
	pthread_t t;
	int rc = pthread_create(&t, NULL, thr, &r);
	if (rc == 0)
		pthread_join(t, NULL);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	snprintf(buf, sizeof buf, "ptr=%d pid=%d thread=%d tls=%d pi=%.5f mono=%s", (int)(sizeof(void *) * 8), (int)getpid(),
		 r, tls_val, 3.14159265, ts.tv_sec > 0 ? "ok" : "ng");
	__android_log_print(4, "App32", "native %s", buf);
	return (*env)->NewStringUTF(env, buf);
}
