# Pipa NT36532 ACK port

Initial panel-only import is an exact copy of the archived reference file:
/root/pipa-ack612/references/mainline-612-archive/pipa-linux-6.12-bringup-main/
drivers/gpu/drm/panel/panel-novatek-nt36532.c

SHA256 b31c1207849303c7fff456e0d054eaf005472d013cbf09836f73d44030832599.
Its existing GPL-2.0-only license and author notice are preserved.
This is a local archived file, not a verified upstream commit checkout.
It is not wired or compiled by the initial import. Subsequent patches adapt
it explicitly rather than importing the archived DRM subsystem wholesale.

Hardware regulator evidence from E404 HyperOS4.0-404-stable at
a1f8966976f8064362bb7933a28ea100635556fa:
vendor/qcom/pipa-sm8250.dtsi defines 1.3V buck on TLMM36, 1.3V LDO on TLMM13,
5.5V positive bias on TLMM130 and negative bias on TLMM131.
ACK pipa already has the KTZ8866 backlight and bias regulator nodes.

The imported code has diagnostic logging, an archived-only
dsc_slice_per_pkt field, and error/lifetime paths needing review. Import is
not validation. Verify DSC packetization against the native ACK DSI driver,
and preserve genuine regulator, DSI and panel errors. No visible scanout
is established by compiling, connector enumeration or atomic commits alone.

ACK adaptation now enables all five panel rails through real regulators,
unwinds them on initialization/PPS/compression errors, retains the secondary
DSI OF node through device registration, and does not guess display-maker ID
when its read fails. The archived command bytes and timing are retained for
the first diagnostic test. Initially bonded PPS width was per interface; the
native MSM host explicitly supports two slices per DSI packet, with one-slice
default for existing panels and mode-validation of packet counts.

Correction after direct archived-source comparison: archived dsi_host.c
actually sets dsc->pic_width to full mode->hdisplay, as native ACK does.
The earlier claim that it used per-interface width was incorrect. Restore
full picture width1800, preserving per-link timing split900. DPU consumes
the same DSC object, so changing its picture width also changes DPU setup.
This source correction needs hardware validation, not assumed scanout.

The new board include enables native MDSS and dual DSI/7nm PHY providers.
MSM DRM is in display-only mode: no native Adreno driver registration, GPU
component claim or render node. KGSL retains GPU ownership. The parent
simple-framebuffer is preserved for initial diagnostic output until DRM
takeover. Test the resulting hardware behavior before treating it as working.

0070 hardware test returns Android ADB but no DSI connector: panel probing
waits for the KTZ8866 supplier at a8c000 I2C, and /sys/bus/i2c/devices is empty.
The config lacked I2C_QCOM_GENI;0071 enables the actual native controller.
The same boot reports dummy refgen supplies and early PLL lock errors.
The archived board has an SM8250 REFGEN provider at0x088e7000/0x84; this
provider is already implemented in ACK. The follow-up wires that actual
provider to both DSI hosts instead of using dummy regulators. Whether it
resolves PLL lock errors still requires a hardware test.

0072 did not return ADB in the initial observation window. Prepare a narrow
comparison by temporarily removing its REFGEN node/supplies/config while
retaining GENI I2C from0071. This restores the pre-REFGEN DSI resource path
and separates that addition from I2C and the newly unblocked panel bind.
It does not establish that REFGEN caused the failure, and is not a final
regulator solution. Preserve0072 as the comparison artifact and recover logs
before attributing the regression to a driver.

Follow-up pin audit found an independent board mismatch exposed by enabling
GENI I2C: inherited i2c13 selects qup_i2c13_default (GPIO36/37), while E404
pipa uses GPIO36 as the panel buck enable. E404 pipa-sm8250.dtsi explicitly
disables both qupv3_se0_i2c and qupv3_se13_i2c; its backlight is SE11.
Disable the two inherited fuel-gauge controllers to match that reference
and prevent QUP13 from muxing the display enable away. The fuel-gauge child
nodes remain inactive. This is a verified DT conflict, not proof of the
0072 boot stall's cause; there is still no captured0072 kernel log.
