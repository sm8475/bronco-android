# SPDX-License-Identifier: Apache-2.0
DEVICE_PATH := device/motorola/bronco
FIRMWARE_PATH := vendor/motorola/bronco-firmware

PRODUCT_SHIPPING_API_LEVEL := 33
BOARD_SHIPPING_API_LEVEL := 202604
TARGET_SCREEN_WIDTH := 1080
TARGET_SCREEN_HEIGHT := 2400
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := 400dpi
PRODUCT_USE_DYNAMIC_PARTITIONS := true
PRODUCT_BUILD_SUPER_PARTITION := true

# The kernel is newer than any that Android's lists know.
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota/launch_with_vendor_ramdisk.mk)

# Full A/B packages use kernel snapshots. Keep the command-line client on debug builds.
PRODUCT_PACKAGES += \
    otapreopt_script \
    update_engine \
    update_engine_sideload \
    update_verifier
PRODUCT_PACKAGES_DEBUG += update_engine_client

AB_OTA_POSTINSTALL_CONFIG += \
    RUN_POSTINSTALL_system=true \
    POSTINSTALL_PATH_system=system/bin/otapreopt_script \
    FILESYSTEM_TYPE_system=ext4 \
    POSTINSTALL_OPTIONAL_system=true

# Compile the feed URL into Updater even when other overlays are runtime overlays.
PRODUCT_COPY_FILES += $(DEVICE_PATH)/init/gpio-keys.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/gpio-keys.kl
PRODUCT_PACKAGE_OVERLAYS += $(DEVICE_PATH)/overlay-lineage
PRODUCT_ENFORCE_RRO_EXCLUDED_OVERLAYS += $(DEVICE_PATH)/overlay-lineage

PRODUCT_SOONG_NAMESPACES += \
    hardware/motorola \
    external/v4l2_codec2 \
    hardware/qcom-caf/bootctrl \
    hardware/qcom-caf/wlan \
    hardware/qcom-caf/wlan/qcwcn

# Dedicated recovery ramdisk
PRODUCT_COPY_FILES += $(DEVICE_PATH)/init/bronco-protect.sh:recovery/root/system/bin/bronco-protect.sh
PRODUCT_COPY_FILES += $(DEVICE_PATH)/init/init.recovery.qcom.rc:recovery/root/init.recovery.qcom.rc
PRODUCT_PACKAGES += \
    android.hardware.boot-service.qti.recovery \
    android.hardware.health-service.example_recovery \
    toybox_recovery

# Start
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/init/init.qcom.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qcom.rc \
    $(DEVICE_PATH)/init/ueventd.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc \
    $(DEVICE_PATH)/init/fstab.qcom:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.qcom \
    $(DEVICE_PATH)/init/fstab.qcom:$(TARGET_COPY_OUT_VENDOR_RAMDISK)/first_stage_ramdisk/fstab.qcom

PRODUCT_PACKAGES += \
    bronco-clock \
    bronco-protect \
    bronco-usb-awake

# Audio
PRODUCT_PACKAGES += \
    adsprpcd \
    audio-modules \
    speaker-calibration \
    com.android.hardware.audio

PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/prebuilt/out/motorola-bronco-tplg.bin:$(TARGET_COPY_OUT_VENDOR)/firmware/qcom/sm8475/motorola-bronco-tplg.bin \
    $(DEVICE_PATH)/audio/audio_effects_config.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects_config.xml \
    $(DEVICE_PATH)/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    $(DEVICE_PATH)/audio/primary_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/primary_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    $(DEVICE_PATH)/audio/bluetooth_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    frameworks/av/services/audiopolicy/config/surround_sound_configuration_5_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/surround_sound_configuration_5_0.xml

# Camera
PRODUCT_PACKAGES += \
    android.hardware.camera.provider-service.bronco

PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/camera/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    $(DEVICE_PATH)/prebuilt/out/ipa_softisp.so.sign:$(TARGET_COPY_OUT_VENDOR)/lib64/libcamera/ipa/ipa_softisp.so.sign \
    $(call find-copy-subdir-files,*.yaml,$(DEVICE_PATH)/prebuilt/out,$(TARGET_COPY_OUT_VENDOR)/share/libcamera/ipa/softisp)

# Display and graphics
$(call soong_config_set,minigbm,platform,msm)
PRODUCT_PACKAGES += \
    android.hardware.composer.hwc3-service.drm \
    android.hardware.graphics.allocator-service.minigbm \
    gralloc.minigbm \
    mapper.minigbm \
    vulkan.freedreno

PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/configs/display_port_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_port_0.xml

# Keys, PIN and fingerprints, in the phone's secure world
PRODUCT_PACKAGES += \
    android.hardware.gatekeeper-service.qsee \
    android.hardware.security.keymint-service-qti

# Keep fingerprint unlock on development builds until retry persistence is verified.
ifneq ($(TARGET_BUILD_VARIANT),user)
PRODUCT_PACKAGES += android.hardware.biometrics.fingerprint-service.bronco
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.fingerprint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.fingerprint.xml
endif

# Phone network
ifeq ($(BRONCO_TEST_IMS),true)
# Lineage probes the product as eng before selecting the requested variant.
ifeq ($(TARGET_BUILD_VARIANT),user)
$(error Experimental IMS requires userdebug)
endif
endif

ifeq ($(TARGET_BUILD_VARIANT):$(BRONCO_TEST_IMS),userdebug:true)
$(call inherit-product, hardware/lineage/generic-ims/ims.mk)
PRODUCT_PACKAGES += BroncoCarrierSettings
endif

PRODUCT_PACKAGES += \
    modem-up

# init mounts the modem's factory settings on this folder.
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/radio/fsg.txt:$(TARGET_COPY_OUT_VENDOR)/fsg/fsg.txt

PRODUCT_PACKAGES += gnss-hal-open
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml

# Sensors, vibration, power, battery, updates
PRODUCT_PACKAGES += \
    android.hardware.boot-service.qti \
    android.hardware.health-service.example \
    android.hardware.power-service.bronco \
    android.hardware.sensors-service.bronco \
    MotoActions \
    android.hardware.vibrator-service.bronco

PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/vibrator/excluded-input-devices.xml:$(TARGET_COPY_OUT_VENDOR)/etc/excluded-input-devices.xml \
    $(call find-copy-subdir-files,*,$(FIRMWARE_PATH)/sensors,$(TARGET_COPY_OUT_VENDOR)/etc/sensors/hexagonfs)

# Video
PRODUCT_PACKAGES += \
    video-modules

PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/video/media_codecs_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2.xml \
    $(DEVICE_PATH)/video/android.hardware.media.c2-extended-seccomp_policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/android.hardware.media.c2-extended-seccomp_policy

# Wi-Fi and Bluetooth
PRODUCT_PACKAGES += \
    android.hardware.bluetooth-service.default \
    bronco-radio \
    hostapd \
    wpa_supplicant \
    wpa_supplicant.conf
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/wireless/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf

# Firmware
PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*,$(FIRMWARE_PATH)/firmware,$(TARGET_COPY_OUT_VENDOR)/firmware)

# NFC: reading and writing tags
PRODUCT_PACKAGES += android.hardware.nfc-service.bronco

# What the phone can do
PRODUCT_COPY_FILES += \
    $(foreach f, \
        android.hardware.bluetooth_le \
        android.hardware.camera.flash-autofocus \
        android.hardware.camera.front \
        android.hardware.nfc \
        android.hardware.opengles.aep \
        android.hardware.sensor.accelerometer \
        android.hardware.sensor.gyroscope \
        android.hardware.sensor.light \
        android.hardware.sensor.proximity \
        android.hardware.telephony.data \
        android.hardware.telephony.gsm \
        android.hardware.telephony.messaging \
        android.hardware.telephony.radio.access \
        android.hardware.telephony.subscription \
        android.hardware.touchscreen.multitouch.jazzhand \
        android.hardware.usb.host \
        android.hardware.vulkan.compute-0 \
        android.hardware.vulkan.level-1 \
        android.hardware.vulkan.version-1_4 \
        android.hardware.wifi \
        handheld_core_hardware, \
        frameworks/native/data/etc/$(f).xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/$(f).xml) \
    $(DEVICE_PATH)/configs/unavailable-features.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/unavailable-features.xml

# Settings of the system for this phone
PRODUCT_PACKAGES += \
    BroncoAperture \
    BroncoFramework \
    BroncoSystemUI
