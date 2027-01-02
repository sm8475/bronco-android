# SPDX-License-Identifier: Apache-2.0
DEVICE_PATH := device/motorola/bronco
FIRMWARE_PATH := vendor/motorola/bronco-firmware

TARGET_ARCH := arm64
TARGET_ARCH_VARIANT := armv8-2a-dotprod
TARGET_CPU_ABI := arm64-v8a
TARGET_CPU_VARIANT := generic
TARGET_CPU_VARIANT_RUNTIME := kryo385
TARGET_BOARD_PLATFORM := sm8475
TARGET_BOOTLOADER_BOARD_NAME := bronco
TARGET_NO_BOOTLOADER := true

# Kernel
TARGET_KERNEL_SOURCE := kernel/motorola/sm8475
TARGET_KERNEL_CONFIG := sm8475_defconfig
TARGET_KERNEL_CONFIG_EXT := $(DEVICE_PATH)/configs/android.config
ifeq ($(TARGET_BUILD_VARIANT),user)
TARGET_KERNEL_CONFIG_EXT += $(DEVICE_PATH)/configs/user.config
else
TARGET_KERNEL_CONFIG_EXT += $(DEVICE_PATH)/configs/debug.config
endif
# The version is in configs/android.config. Here each change of it would make Soong start over.
TARGET_KERNEL_ADDITIONAL_FLAGS := LOCALVERSION=
TARGET_DTB_LIST_WILDCARD := qcom/sm8475-motorola-bronco
BOARD_KERNEL_IMAGE_NAME := Image
BOARD_KERNEL_PAGESIZE := 4096
BOARD_KERNEL_BASE := 0x00000000
BOARD_BOOT_HEADER_VERSION := 4
BOARD_MKBOOTIMG_ARGS += --header_version $(BOARD_BOOT_HEADER_VERSION)
BOARD_INCLUDE_DTB_IN_BOOTIMG := true
BOARD_RAMDISK_USE_LZ4 := true
BOARD_USES_GENERIC_KERNEL_IMAGE := true
BOARD_KERNEL_CMDLINE := \
    firmware_class.path=/vendor/firmware \
    oops=panic \
    panic=120 \
    printk.devkmsg=on \
    fbcon=logo-count:1 \
    fbcon=logo-pos:top
BOARD_BOOTCONFIG := \
    androidboot.hardware=qcom \
    androidboot.load_modules_parallel=true \
    androidboot.memcg=1 \
    androidboot.usbcontroller=a600000.usb

# modules.load. init and the services load the rest when they need it.
BOARD_VENDOR_KERNEL_MODULES_LOAD := $(strip $(shell cat $(DEVICE_PATH)/configs/modules.load))

# Partitions, as Motorola lays them out
AB_OTA_UPDATER := true
AB_OTA_PARTITIONS := boot product recovery system system_ext vendor vendor_boot
BOARD_BOOTIMAGE_PARTITION_SIZE := 100663296
BOARD_VENDOR_BOOTIMAGE_PARTITION_SIZE := 100663296
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 104857600
BOARD_EXCLUDE_KERNEL_FROM_RECOVERY_IMAGE := true
BOARD_RECOVERY_MKBOOTIMG_ARGS := --header_version $(BOARD_BOOT_HEADER_VERSION)
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/init/recovery.fstab
TARGET_RECOVERY_PIXEL_FORMAT := RGBX_8888
BOARD_SUPER_PARTITION_SIZE := 7333740544
BOARD_SUPER_PARTITION_GROUPS := mot_dp_group
BOARD_MOT_DP_GROUP_SIZE := 7329546240
BOARD_MOT_DP_GROUP_PARTITION_LIST := product system system_ext vendor
BOARD_FLASH_BLOCK_SIZE := 262144
BOARD_USES_METADATA_PARTITION := true
TARGET_USERIMAGES_USE_F2FS := true
TARGET_COPY_OUT_PRODUCT := product
TARGET_COPY_OUT_SYSTEM_EXT := system_ext
TARGET_COPY_OUT_VENDOR := vendor
BOARD_PRODUCTIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_SYSTEM_EXTIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_EROFS_COMPRESSOR := lz4hc,12
BOARD_EROFS_PCLUSTER_SIZE := 262144

# Wi-Fi, through the interface of the kernel (nl80211)
BOARD_WLAN_DEVICE := qcwcn
BOARD_HOSTAPD_DRIVER := NL80211
BOARD_HOSTAPD_PRIVATE_LIB := lib_driver_cmd_qcwcn
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
BOARD_WPA_SUPPLICANT_PRIVATE_LIB := lib_driver_cmd_qcwcn
BOARD_WPA_SUPPLICANT_PRIVATE_LIB_EVENT := "ON"
# Also installs the init service for the AIDL supplicant.
WIFI_HIDL_UNIFIED_SUPPLICANT_SERVICE_RC_ENTRY := true
WIFI_FEATURE_HOSTAPD_11AX := true
WPA_SUPPLICANT_VERSION := VER_0_8_X

# Properties, SELinux
TARGET_SYSTEM_PROP += $(DEVICE_PATH)/system.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/vendor.prop
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor
DEVICE_MATRIX_FILE := $(DEVICE_PATH)/configs/compatibility_matrix.xml

# The signed parts of the firmware are ELF files.
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# The bootloader is unlocked, so nothing checks these signatures.
BOARD_AVB_ENABLE := true
BOARD_AVB_MAKE_VBMETA_IMAGE_ARGS += --flags 3

# The secure world only gives out keys when this matches the system.
VENDOR_SECURITY_PATCH := $(PLATFORM_SECURITY_PATCH)

# libvintf loads vendor HAL fragments only after reading the base manifest.
DEVICE_MANIFEST_FILE := $(DEVICE_PATH)/configs/manifest.xml
ifeq ($(TARGET_BUILD_VARIANT):$(BRONCO_TEST_IMS),userdebug:true)
DEVICE_MANIFEST_FILE += $(DEVICE_PATH)/radio/ims.xml
endif
