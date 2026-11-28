ifeq ($(LHM_UMC_RENOIR),1)
obj-m := lhm_umc_renoir_probe.o
lhm_umc_renoir_probe-y := lhm_umc_word_probe.o
ccflags-y += -DLHM_UMC_RENOIR
else ifeq ($(LHM_UMC_PINNACLE_RESEARCH),1)
obj-m := lhm_umc_pinnacle_probe.o
lhm_umc_pinnacle_probe-y := lhm_umc_word_probe.o
ccflags-y += -DLHM_UMC_PINNACLE_RESEARCH
else
obj-m := lhm_umc_word_probe.o
endif
