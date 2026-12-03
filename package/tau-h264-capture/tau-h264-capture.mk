################################################################################
#
# tau-h264-capture
#
################################################################################

TAU_H264_CAPTURE_VERSION = 1
TAU_H264_CAPTURE_SITE = $(BR2_EXTERNAL_V3S3_PATH)/package/tau-h264-capture
TAU_H264_CAPTURE_SITE_METHOD = local

define TAU_H264_CAPTURE_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -Wall -Wextra -pthread \
		$(@D)/tau-h264-capture.c -o $(@D)/tau-h264-capture
endef

define TAU_H264_CAPTURE_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/tau-h264-capture \
		$(TARGET_DIR)/usr/bin/tau-h264-capture
endef

$(eval $(generic-package))
