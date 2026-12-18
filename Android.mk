LOCAL_PATH := $(call my-dir)
ifeq ($(TARGET_DEVICE),pisces)
include $(call all-named-subdir-makefiles,pisces/camera pisces/lights pisces/shims pisces/vibrator)
endif
