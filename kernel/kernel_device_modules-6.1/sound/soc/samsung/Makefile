# SPDX-License-Identifier: GPL-2.0

# 
ifneq ($(CONFIG_SND_SOC_SAMSUNG_AUDIO_ACCDET),)
snd-soc-sec-audio-objs := sec_audio_sysfs.o sec_accdet_sysfs_cb.o
obj-$(CONFIG_SND_SOC_SAMSUNG_AUDIO_ACCDET) += snd-soc-sec-audio.o
else
obj-$(CONFIG_SND_SOC_SAMSUNG_AUDIO) += sec_audio_sysfs.o
endif

obj-$(CONFIG_SND_SOC_SAMSUNG_AUDIO) += snd_debug_proc.o
