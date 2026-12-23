// Android entry glue.
//
// SDLActivity (Java) loads libmain.so and calls the exported SDL_main(argc, argv)
// on a dedicated native thread. The game keeps its own main() (runtime/main.c);
// this file only bridges the two names, and sends stdout/stderr to logcat
// (tag "tkdr") because Android discards the standard streams of apps.
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <jni.h>

#include <android/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int main(int argc, char **argv);
extern void ui_android_back(void);

// Reads the pipe that stdout/stderr were pointed at and forwards each line to logcat.
static void *logcat_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    FILE *f = fdopen(fd, "r");
    if (!f) return NULL;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        __android_log_write(ANDROID_LOG_INFO, "tkdr", line);
    }
    return NULL;
}

static void logcat_stdio(void) {
    int p[2];
    if (pipe(p) != 0) return;
    dup2(p[1], STDOUT_FILENO);
    dup2(p[1], STDERR_FILENO);
    close(p[1]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    pthread_t t;
    if (pthread_create(&t, NULL, logcat_thread, (void *)(intptr_t)p[0]) == 0) pthread_detach(t);
}

int SDL_main(int argc, char **argv) {
    logcat_stdio();
    return main(argc, argv);
}

// org.tkdr.recomp.TkdrActivity.nativeBack(): Android Back button / gesture.
// Runs on the UI thread; ui_android_back() only raises a flag for the game loop.
JNIEXPORT void JNICALL Java_org_tkdr_1recomp_TkdrActivity_nativeBack(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    ui_android_back();
}
