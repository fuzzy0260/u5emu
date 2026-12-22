# The portable core from ../../../../../core plus the JNI layer. No other libraries.
LOCAL_PATH := $(call my-dir)
CORE := $(LOCAL_PATH)/../../../../../core
include $(CLEAR_VARS)
LOCAL_MODULE := u5emu
LOCAL_C_INCLUDES := $(CORE)
LOCAL_SRC_FILES := u5jni.c $(addprefix $(CORE)/,u5cpu.c u5mach.c u5dev.c u5track.c u5folder.c u5plat.c u5session.c)
LOCAL_CFLAGS := -O3 -std=c11 -Wall -Wno-unused-function -Wno-misleading-indentation -fvisibility=hidden
LOCAL_LDLIBS := -llog -laaudio -lm
include $(BUILD_SHARED_LIBRARY)
