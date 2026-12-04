#!/bin/bash

#1. target config
BUILD_TARGET=pa3q_eur_openx
export MODEL=$(echo $BUILD_TARGET | cut -d'_' -f1)
export PROJECT_NAME=${MODEL}
export REGION=$(echo $BUILD_TARGET | cut -d'_' -f2)
export CARRIER=$(echo $BUILD_TARGET | cut -d'_' -f3)
export TARGET_BUILD_VARIANT=user
export BUILD_NUMBER=S938BXXUCDZIF
		
		
#2. Chipset common config
CHIPSET_NAME=sun
KERNEL_VARIANT=perf
KERNEL_VARIANT=${KERNEL_VARIANT:-gki}
                        
export ANDROID_BUILD_TOP=$(pwd)
export TARGET_PRODUCT=gki
export TARGET_BOARD_PLATFORM=${CHIPSET_NAME}

export ANDROID_PRODUCT_OUT=${ANDROID_BUILD_TOP}/out/target/product/${MODEL}
export OUT_DIR=${ANDROID_BUILD_TOP}/out/msm-kernel-${CHIPSET_NAME}-${KERNEL_VARIANT}
mkdir -p "${ANDROID_PRODUCT_OUT}"

# for Lcd(techpack) driver build
export KBUILD_EXTRA_SYMBOLS="${ANDROID_BUILD_TOP}/out/vendor/qcom/opensource/mmrm-driver/Module.symvers                                                                         ${ANDROID_BUILD_TOP}/out/vendor/qcom/opensource/mm-drivers/hw_fence/Module.symvers                                                                         ${ANDROID_BUILD_TOP}/out/vendor/qcom/opensource/mm-drivers/sync_fence/Module.symvers                                                                         ${ANDROID_BUILD_TOP}/out/vendor/qcom/opensource/mm-drivers/msm_ext_display/Module.symvers                                                                         ${ANDROID_BUILD_TOP}/out/vendor/qcom/opensource/securemsm-kernel/Module.symvers                                                                         "
# for Audio(techpack) driver build
export MODNAME=audio_dlkm

# Set KERNEL_ONLY=1 to build only the kernel Image (no modules, dtbo, boot.img, etc.)
# This significantly speeds up builds when you only need the kernel image
export KERNEL_ONLY=1

export KBUILD_EXT_MODULES="../vendor/qcom/opensource/mm-drivers/msm_ext_display                           ../vendor/qcom/opensource/mm-drivers/sync_fence                           ../vendor/qcom/opensource/mm-drivers/hw_fence                           ../vendor/qcom/opensource/mmrm-driver                           ../vendor/qcom/opensource/securemsm-kernel                           ../vendor/qcom/opensource/display-drivers/msm                           ../vendor/qcom/opensource/audio-kernel                           ../vendor/qcom/opensource/camera-kernel                           "

#3. build kernel
RECOMPILE_KERNEL=1 ./kernel_platform/build/android/prepare_vendor.sh ${CHIPSET_NAME} ${KERNEL_VARIANT}
