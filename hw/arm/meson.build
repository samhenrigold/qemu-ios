arm_ss = ss.source_set()
arm_common_ss = ss.source_set()
arm_common_ss.add(when: 'CONFIG_ARM_VIRT', if_true: files('virt.c'))
arm_common_ss.add(when: 'CONFIG_ACPI', if_true: files('virt-acpi-build.c'))
arm_common_ss.add(when: 'CONFIG_DIGIC', if_true: files('digic_boards.c'))
arm_common_ss.add(when: 'CONFIG_EMCRAFT_SF2', if_true: files('msf2-som.c'))
arm_common_ss.add(when: 'CONFIG_INTEGRATOR', if_true: files('integratorcp.c'))
arm_common_ss.add(when: 'CONFIG_MICROBIT', if_true: files('microbit.c'))
arm_common_ss.add(when: 'CONFIG_MPS3R', if_true: files('mps3r.c'))
arm_common_ss.add(when: 'CONFIG_MUSICPAL', if_true: [files('musicpal.c')])
arm_common_ss.add(when: 'CONFIG_NETDUINOPLUS2', if_true: files('netduinoplus2.c'))
arm_common_ss.add(when: 'CONFIG_OLIMEX_STM32_H405', if_true: files('olimex-stm32-h405.c'))
arm_common_ss.add(when: 'CONFIG_NPCM7XX', if_true: files('npcm7xx.c', 'npcm7xx_boards.c'))
arm_common_ss.add(when: 'CONFIG_NPCM8XX', if_true: files('npcm8xx.c', 'npcm8xx_boards.c'))
arm_common_ss.add(when: 'CONFIG_REALVIEW', if_true: files('realview.c'))
arm_common_ss.add(when: 'CONFIG_SBSA_REF', if_true: files('sbsa-ref.c'))
arm_common_ss.add(when: 'CONFIG_STELLARIS', if_true: files('stellaris.c'))
arm_common_ss.add(when: 'CONFIG_STM32VLDISCOVERY', if_true: files('stm32vldiscovery.c'))
arm_common_ss.add(when: 'CONFIG_ZYNQ', if_true: files('xilinx_zynq.c'))
arm_common_ss.add(when: 'CONFIG_SABRELITE', if_true: files('sabrelite.c'))

arm_common_ss.add(when: 'CONFIG_ARM_V7M', if_true: files('armv7m.c'))
arm_common_ss.add(when: 'CONFIG_EXYNOS4', if_true: files('exynos4210.c'))
arm_common_ss.add(when: 'CONFIG_DIGIC', if_true: files('digic.c'))
arm_common_ss.add(when: 'CONFIG_OMAP', if_true: files('omap1.c'))
arm_common_ss.add(when: 'CONFIG_ALLWINNER_A10', if_true: files('allwinner-a10.c', 'cubieboard.c'))
arm_common_ss.add(when: 'CONFIG_ALLWINNER_H3', if_true: files('allwinner-h3.c', 'orangepi.c'))
arm_common_ss.add(when: 'CONFIG_ALLWINNER_R40', if_true: files('allwinner-r40.c', 'bananapi_m2u.c'))
arm_common_ss.add(when: 'CONFIG_MAX78000_SOC', if_true: files('max78000_soc.c'))
arm_ss.add(when: 'CONFIG_RASPI', if_true: files('bcm2836.c', 'raspi.c'))
arm_common_ss.add(when: ['CONFIG_RASPI', 'TARGET_AARCH64'], if_true: files('bcm2838.c', 'raspi4b.c'))
arm_common_ss.add(when: 'CONFIG_STM32F100_SOC', if_true: files('stm32f100_soc.c'))
arm_common_ss.add(when: 'CONFIG_STM32F205_SOC', if_true: files('stm32f205_soc.c'))
arm_common_ss.add(when: 'CONFIG_STM32F405_SOC', if_true: files('stm32f405_soc.c'))
arm_common_ss.add(when: 'CONFIG_B_L475E_IOT01A', if_true: files('b-l475e-iot01a.c'))
arm_common_ss.add(when: 'CONFIG_STM32L4X5_SOC', if_true: files('stm32l4x5_soc.c'))
arm_common_ss.add(when: 'CONFIG_XLNX_ZYNQMP_ARM', if_true: files('xlnx-zynqmp.c', 'xlnx-zcu102.c'))
arm_common_ss.add(when: 'CONFIG_XLNX_VERSAL', if_true: files('xlnx-versal.c', 'xlnx-versal-virt.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX25', if_true: files('fsl-imx25.c', 'imx25_pdk.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX31', if_true: files('fsl-imx31.c', 'kzm.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX6', if_true: files('fsl-imx6.c'))
arm_ss.add(when: 'CONFIG_ASPEED_SOC', if_true: files(
  'aspeed.c',
  'aspeed_soc_common.c',
  'aspeed_ast2400.c',
  'aspeed_ast2400_palmetto.c',
  'aspeed_ast2400_quanta-q71l.c',
  'aspeed_ast2400_supermicrox11.c',
  'aspeed_ast2500_evb.c',
  'aspeed_ast2500_fp5280g2.c',
  'aspeed_ast2500_g220a.c',
  'aspeed_ast2500_romulus.c',
  'aspeed_ast2500_sonorapass.c',
  'aspeed_ast2500_supermicro-x11spi.c',
  'aspeed_ast2500_tiogapass.c',
  'aspeed_ast2500_witherspoon.c',
  'aspeed_ast2500_yosemitev2.c',
  'aspeed_ast2600.c',
  'aspeed_ast2600_bletchley.c',
  'aspeed_ast2600_catalina.c',
  'aspeed_ast2600_evb.c',
  'aspeed_ast2600_fby35.c',
  'aspeed_ast2600_fuji.c',
  'aspeed_ast2600_gb200nvl.c',
  'aspeed_ast2600_qcom-dc-scm-v1.c',
  'aspeed_ast2600_qcom-firework.c',
  'aspeed_ast2600_rainier.c',
  'aspeed_ast10x0.c',
  'aspeed_ast10x0_evb.c',
  'fby35.c'))
arm_common_ss.add(when: ['CONFIG_ASPEED_SOC', 'TARGET_AARCH64'], if_true: files(
  'aspeed_ast1700.c',
  'aspeed_ast27x0.c',
  'aspeed_ast27x0_evb.c',
  'aspeed_ast27x0-fc.c',
  'aspeed_ast27x0-ssp.c',
  'aspeed_ast27x0-tsp.c',
  'aspeed_coprocessor_common.c'))
arm_common_ss.add(when: 'CONFIG_MPS2', if_true: files('mps2.c'))
arm_common_ss.add(when: 'CONFIG_MPS2', if_true: files('mps2-tz.c'))
arm_common_ss.add(when: 'CONFIG_MSF2', if_true: files('msf2-soc.c'))
arm_common_ss.add(when: 'CONFIG_MUSCA', if_true: files('musca.c'))
arm_common_ss.add(when: 'CONFIG_ARMSSE', if_true: files('armsse.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX7', if_true: files('fsl-imx7.c', 'mcimx7d-sabre.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX8MP', if_true: files('fsl-imx8mp.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX8MP_EVK', if_true: files('imx8mp-evk.c'))
arm_ss.add(when: 'CONFIG_ARM_SMMUV3', if_true: files('smmuv3.c'))
arm_ss.add(when: 'CONFIG_ARM_SMMUV3_ACCEL', if_true: files('smmuv3-accel.c'))
arm_common_ss.add(when: 'CONFIG_FSL_IMX6UL', if_true: files('fsl-imx6ul.c', 'mcimx6ul-evk.c'))
arm_common_ss.add(when: 'CONFIG_NRF51_SOC', if_true: files('nrf51_soc.c'))
arm_common_ss.add(when: 'CONFIG_XEN', if_true: files(
  'xen-stubs.c',
  'xen-pvh.c',
))

arm_ss.add(when: 'CONFIG_IPAD1', if_true: files('ipad1.c', 's5l8930_dmc.c', 's5l8930_pmgr.c', 's5l8930_gpio.c', 's5l8930_iop.c', 's5l8930_iop_core.c', 's5l8930_sdio.c', 's5l8930_i2c.c', 's5l8930_display.c', 's5l8930_dart.c', 's5l8930_cdma.c', 's5l8930_bbspi.c', 's5l8930_h2fmi.c', 's5l8930_sha1.c', 's5l8930_ltc4099.c', 's5l8930_hdq.c', 's5l8930_i2s.c', 's5l8930_isp.c', 's5l8940_isp.c', 'img_topaz.c', 'h264_encoder.c'))
if host_os == 'darwin'
  arm_ss.add(when: 'CONFIG_IPAD1', if_true: [files('ios-camera.m'), dependency('appleframeworks',
             modules: ['AVFoundation', 'CoreImage', 'CoreMedia', 'CoreVideo', 'Foundation'])])
endif
arm_ss.add(when: 'CONFIG_IPAD1', if_true: files('s5l8920.c', 's5l8920_pmgr.c', 's5l8920_dart.c', 's5l8920_pwm.c', 's5l8920_vxd.c', 's5l8920_vxd_h264.c', 's5l8920_vxd_mpeg4.c', 's5l8920_jpeg.c', 's5l8920_venc.c'))
arm_ss.add(when: 'CONFIG_IPAD1', if_true: files('s5l8950.c', 's5l8950_i2c.c', 's5l8940_i2c.c', 's5l8940_d1881.c', 'cs42l65.c', 'cs35l19.c'))
# Synopsys DWC OTG device core, PHY register file and host TCP bridge: shared by the S5L8720 and S5L8930 machines.
arm_ss.add(when: 'CONFIG_IPOD_TOUCH_1G', if_true: files('ipod_touch_1g.c', 's5l8900_fmc.c', 's5l8900_nand_ecc.c', 's5l8900_adm.c', 's5l8900_amc.c', 's5l8900_camif.c', 's5l8900_lcd_panel.c', 's5l8900_multitouch_z1.c', 'ipod_touch_wm8758.c', 'ipod_touch_piezo.c'))
# The NAND image store: the S5L8900 FMC's, the S5L8720 FMSS's and the S5L8930 IOP's files.
arm_ss.add(when: 'CONFIG_IPOD_TOUCH_1G', if_true: files('nand-image.c'))
arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: files('nand-image.c'))
arm_ss.add(when: 'CONFIG_IPAD1', if_true: files('nand-image.c'))
arm_ss.add(when: 'CONFIG_IPOD_TOUCH_1G', if_true: files('tsl2561.c'))
arm_ss.add(when: 'CONFIG_IPAD1', if_true: files('tsl2561.c'))
arm_ss.add(when: 'CONFIG_IPOD_TOUCH_USB', if_true: files('ipod_touch_usb_otg.c', 'ipod_touch_tcp_usb.c', 'ipod_touch_usb_phys.c'))
arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: files('ipod_touch_2g.c', 'it_iboot.c', 'ipod_touch_clock.c', 'ipod_touch_chipid.c', 'ipod_touch_gpio.c', 'guest-services.c', 'guest-pasteboard.c', 'ios-typist.c', 'guest-package.c', 'ipod-agent.c', 'guest-gles.c', 'ipod_touch_sysic.c', 'ipod_touch_timer.c', 'ipod_touch_spi.c', 'ipod_touch_nor_spi.c', 'ipod_touch_sha1.c', 'ipod_touch_aes.c', 'ipod_touch_pke.c', 'ipod_touch_pcf50633_pmu.c', 'ipod_touch_unknown1.c', 'ipod_touch_wdt.c', 'ipod_touch_mpvd.c', 'ipod_touch_h264.c', 'ipod_touch_scaler.c', 'ipod_touch_swi.c', 'ipod_video.c', 'ipod_touch_lcd.c', 'ipod_touch_mipi_dsi.c', 'ipod_touch_fmss.c', 'ipod_touch_mbx.c', 'ipod_touch_cd3272_mikey.c', 'ipod_touch_cs42l58.c', 'ipod_touch_amc.c', 'i2s_mic.c', 'ipod_touch_i2s.c', 'ipod_touch_lm48821.c', 'ipod_touch_lis302dl.c', 'ipod_touch_multitouch.c', 'ipod_touch_sdio.c', 'bcm_fullmac.c', 'mrvl8686.c', 'ipod_touch_tvout.c', 'ipod_touch_isl29003dl.c', 'ipod_touch_bt.c'))
arm_common_ss.add(when: 'CONFIG_ARM_SMMUV3', if_true: files('smmu-common.c'))
arm_common_ss.add(when: 'CONFIG_COLLIE', if_true: files('collie.c'))
arm_common_ss.add(when: 'CONFIG_EXYNOS4', if_true: files('exynos4_boards.c'))
arm_common_ss.add(when: 'CONFIG_MAX78000FTHR', if_true: files('max78000fthr.c'))
arm_common_ss.add(when: 'CONFIG_NETDUINO2', if_true: files('netduino2.c'))
arm_common_ss.add(when: 'CONFIG_RASPI', if_true: files('bcm2835_peripherals.c'))
arm_common_ss.add(when: 'CONFIG_RASPI', if_true: files('bcm2838_peripherals.c'))
arm_common_ss.add(when: 'CONFIG_STRONGARM', if_true: files('strongarm.c'))
arm_common_ss.add(when: 'CONFIG_SX1', if_true: files('omap_sx1.c'))
arm_common_ss.add(when: 'CONFIG_VERSATILE', if_true: files('versatilepb.c'))
arm_common_ss.add(when: 'CONFIG_VEXPRESS', if_true: files('vexpress.c'))

arm_common_ss.add(files('boot.c'))

# gles-host.c is one renderer with two context backends: a legacy CGL context
# on macOS (created in gles-host.c itself) and an EAGLContext on iOS
# (gles-host-eagl.m). It picks between them on TARGET_OS_IPHONE, so the choice
# here is only which framework and which extra file to add. A host with neither
# framework gets a stub and the guest's GLES HLE probe fails cleanly.
if host_opengl.found() or host_gles.found() or angle_prefix != ''
  # Do not put the QEMU source root on the C++ angle-bracket include path:
  # its VERSION file shadows libc++'s <version> on case-insensitive macOS.
  pvrtc_lib = static_library('ltm-pvrtc', 'powervr/pvrtc.cpp',
                            implicit_include_directories: false,
                            include_directories: include_directories('powervr'))
  pvrtc_dep = declare_dependency(link_with: pvrtc_lib)
endif
if angle_only
  arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: [files('gles-host.c'), host_angle, pvrtc_dep])
elif host_opengl.found()
  arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: [files('gles-host.c'), host_opengl, pvrtc_dep])
  if angle_prefix != ''
    arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: [files('gles-host-angle.c'), host_angle])
  endif
elif host_gles.found()
  # gles-host-eagl.c is C, not Objective-C, and explains at length why: an
  # Objective-C source anywhere in qemu-system-arm makes meson link the target
  # with objc_LINKER, and configure emits no objc_link_args, so the iOS
  # sysroot's --extra-ldflags vanish from the link.
  arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G',
             if_true: [files('gles-host.c', 'gles-host-eagl.c'), host_gles, pvrtc_dep])
else
  arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: files('gles-host-stub.c'))
endif


if host_os == 'darwin'
  arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: dependency('appleframeworks',
    modules: ['CoreFoundation', 'CoreMedia', 'CoreVideo', 'VideoToolbox']))
endif

# Raw AAC DMA may hold several frames without packet boundaries. AudioToolbox
# requires those boundaries; libavcodec can consume the actual guest stream.
ipod_avcodec = dependency('libavcodec', required: false)
ipod_avutil = dependency('libavutil', required: false)
if ipod_avcodec.found() and ipod_avutil.found()
  arm_ss.add(when: 'CONFIG_IPOD_TOUCH_2G', if_true: declare_dependency(
    dependencies: [ipod_avcodec, ipod_avutil], compile_args: ['-DIT_HAVE_AVCODEC']))
else
  warning('libavcodec/libavutil not found: the iPod touch 2G will decode no H.264 video and no raw AAC')
endif

hw_arch += {'arm': arm_ss}
hw_common_arch += {'arm': arm_common_ss}
