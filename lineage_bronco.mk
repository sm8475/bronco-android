# SPDX-License-Identifier: Apache-2.0
# API 33 defaults to HIDL CAS, which the 202604 framework matrix rejects.
TARGET_REQUIRES_HIDL_CAS_HAL := false

$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)
$(call inherit-product, device/motorola/bronco/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# Lineage disables ro.debuggable even on userdebug. Keep USB debugging
# available after setup without bypassing host authentication.
ifeq ($(TARGET_BUILD_VARIANT),userdebug)
PRODUCT_PRODUCT_PROPERTIES += persist.sys.usb.config=adb
endif

PRODUCT_NAME := lineage_bronco
PRODUCT_DEVICE := bronco
PRODUCT_BRAND := motorola
PRODUCT_MANUFACTURER := motorola
PRODUCT_MODEL := ThinkPhone by motorola
