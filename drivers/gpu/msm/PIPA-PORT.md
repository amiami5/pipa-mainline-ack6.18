# Pipa ACK 6.12 KGSL work in progress

## Source provenance

The initial import used the unmodified tracked files at commit
`b4cac003e5489a00b25e8116283bdad8712cf78b` from
https://github.com/sonyxperiadev/vendor-qcom-opensource-graphics-kernel.git,
branch `gfx-kernel.lnx.1.0.r43-rel`. Original licensing and copyright notices
are preserved. This is a Sony mirror of the Qualcomm graphics driver, not a
verified direct CLO checkout. It includes A650/A650v2 and a Kona configuration.

The ACK starting point is `fabcfb86c661`, tagged locally as
`pipa-ack612-android-adb-20261127`. Importing this directory does not connect it
to the parent Kconfig/Makefile and does not change pipa_defconfig or the DT.
Subsequent sequential patches adapt that snapshot. It is not a working or
enabled ACK KGSL port.

The initial ACK adaptation replaces the downstream qcom_io_pgtable_info and
qcom_alloc/free_io_pgtable_ops with io_pgtable_cfg and native ARM_64_LPAE_S1
operations. Scatterlist mapping uses the native supported-page-size bitmap,
tracks partial progress before rollback, and rejects zero progress. Existing
explicit domain IOTLB invalidation is retained. The six fault-counter slots
match the reference E404 iommu.h bit assignments (read/write plus bits 2--5);
this does not supply an ACK fault-handler translation yet.

Validation so far: kgsl_timeline.o compiles against the ACK diagnostic output.
This validates one consumer of the revised shared page-table structure, not
the full IOMMU implementation or GPU driver. Downstream-only calls remain in
kgsl_iommu.c pending adaptation; no KGSL hardware test is justified yet.

## Initial compile and interface audit

An external-module probe against the ACK diagnostic output failed on missing
`linux/qcom-iommu-util.h` and `linux/msm_sysstats.h`. Providing only those
headers would not supply their implementations or resolve ABI differences.

In particular, kgsl_iommu.c uses downstream fields and functions absent from
the ACK adreno-smmu-priv interface:

- `adreno_smmu_priv.pgtbl_info`, qcom_alloc_io_pgtable_ops and its corresponding
  free routine;
- qcom_arm_lpae_map_sg/unmap_pages;
- context-bank and ASID accessors, fault-model and secure-VMID configuration;
- Qualcomm LLC page-table quirks and KGSL SCM aperture calls.

ACK drivers/gpu/drm/msm/msm_iommu.c already implements real per-process page
tables using get_ttbr1_cfg, set_ttbr0_cfg, alloc_io_pgtable_ops, map_pages,
unmap_pages and IOTLB invalidation. This is a promising implementation reference,
not proof of a drop-in replacement: context-bank discovery, fault handling,
secure mappings and cache attributes still require an explicit design.

Other dependencies include DCVS/L3 voting, downstream device-tree helpers,
sysstats and optional hardware fences. Audit the A650 execution path before
deciding which dependencies need porting. Do not replace required operations
with no-op success or guessed context-bank numbers.

## Additional reference and optional facilities

The DCVS compatibility header under compat/soc/qcom is an unmodified copy of
include/soc/qcom/dcvs.h from OnePlusOSS/android_kernel_oneplus_sm8750 commit
6028f47faddaa27700f8dd3a1d83906ea8f27170, branch
oneplus/sm8750_b_16.0.0_oneplus_13 (Linux 6.6.118). Its original disabled-provider
paths return -ENODEV/NULL. This imports declarations and the vendor's explicit
unavailable behavior, not a DCVS controller or successful L3 voting. The current
ACK has no CONFIG_QCOM_DCVS provider; do not advertise functioning L3 votes.

The same reference's SCM implementation and its command constants were checked
against E404: MP service 0x0c, CP aperture command 0x1b, selector 0 (normal) or
1 (LPAC), four value arguments. GPU init registers use service 0x28 / command 1,
matching ACK qcom_scm_gpu_init_regs. ZAP shutdown preserves the reference's one
retry after 5000 ms only on failure, using ACK's actual PAS shutdown call.
The new SCM helper and kgsl_util.o compile, but these GPU paths are untested on
hardware. Private SMMU callbacks now expose real allocated CB/ASID values;
the ACK SMMU object and existing DRM MSM consumer compile with the extension.

MSM_SYSSTATS registration is conditional, matching the reference header's
disabled-facility behavior. ACK's native memory accounting and KGSL stats
remain. No extra sysstats service or UAPI device is installed.

The Kbuild is still not connected to the parent GPU Makefile/Kconfig.
The current pipa_defconfig and flashed image remain the diagnostic milestone.

The compatibility msm_performance.h retains only the reference's graphics
event notification API, omitting unrelated PLH macros. As in that reference,
there is no event consumer when CONFIG_MSM_PERFORMANCE is disabled. This does
not replace GPU fences, dispatch, or completion tracking. Kbuild now derives
its own source path and respects explicit CONFIG_QCOM_KGSL selection, without
forcing the driver on in standalone builds. The dispatch and all three HFI
generation consumers compile against the ACK output.

The secure GPU DCVS call descriptors and availability checks were imported
from that pinned core reference into ACK's existing SCM implementation. The
transport stays ACK, including atomic vs sleeping calls and secure result
handling. This is separate from the optional CPU/L3 DCVS provider above.
SCM, governor_msm_adreno_tz.o and adreno_sysfs.o compile; no governor or
secure-frequency-scaling operation has been tested on the device yet.

## Hardware and userspace boundaries

The native ACK backend compiles every KGSL translation unit and links the
relocatable msm_kgsl.o. The first modpost attempt lacked Module.symvers (log:
codex-work/kgsl-ack-native-link.log). After an incremental base Image/dtbs/modules
build generated the real symbol table, external-module modpost, .ko linking and
BTF generation all passed without bypassing undefined-symbol errors. Log:
codex-work/kgsl-ack-symbol-verified-link.log. No module-load or GPU hardware test
is claimed by these build checks.

This is explicitly a non-protected GPU bring-up backend. mmu.secured is false,
so protected GPU allocation requests are rejected by the existing allocation
checks; secure-context probing returns -EOPNOTSUPP. Secure GPU SMMU/VMID setup
is not implemented or emulated. This does not disable QSEE, keystore, ICE or
storage encryption. GPU data LLCC remains separate; GPU page-table (HTW) LLCC
is not requested because its downstream memory attributes are not ported.

Native IOMMU TLB management remains enabled, including an explicit boot-time
flush. Fault classes are recovered from real SMMU FSR bits instead of assuming
ACK provides downstream fault flags. The existing recovery path still needs
hardware validation. Context setup now checks missing child devices, returns
native domain errors, releases references on failure and checks TTBR0 setup
results. No guessed CB/ASID or secure mappings are substituted.

The ACK port now requires qcom,chipid in the GPU DT instead of silently relying
on downstream partinfo APIs. GPU model and Vulkan ID retain their existing
DT-first / actual-chip-ID fallbacks. Feature code comes from ACK's native SMEM
helper; internal product code is read from the real versioned SMEM record with
length/range checks. Unknown codes remain unknown. This targets the pipa board
description; the omitted downstream part-name mapping fallback has not been
ported for newer boards. adreno.o compiles against the ACK output.

Do not enable both MSM DRM GPU and KGSL against the same GPU/SMMU resources.
The display controller is separate: KGSL does not implement DPU/DSI/panel.
The current vendor composer fails drmOpen while only simpledrm is present.
Verify current libgsl provenance/backend before interpreting a KGSL test.
Keep the working wrapped-key, QSEE, data mount and ADB milestone recoverable.

The KGSL SMMU wrapper now obtains its translated register resource through
platform_get_resource rather than reading two raw DT cells. ACK SM8250 uses
two address and two size cells, unlike the old downstream SoC bus. Mapping
remains non-exclusive because the native SMMU driver owns the hardware.
The external module builds and passes modpost after this change.

Board provenance: E404 vendor/qcom/Makefile pairs pipa-sm8250-overlay.dtbo
with kona-v2.1.dtb. kona-v2.1.dtsi includes kona-v2.1-gpu.dtsi, which overrides
qcom,chipid to 0x06050002. This matches ACK pipa's msm-id revision 0x20001.
The old DDR7/DDR8 bus vectors are binary-KB/s values (division by 1024);
native ICC uses decimal kB/s. Convert units when constructing the new flat
qcom,bus-table arrays rather than copying the downstream four-cell vectors.

The parent GPU Kconfig and Kbuild now expose KGSL. Board options live in
pipa_defconfig rather than downstream ARCH_KONA command-line overrides.
An incremental full Image/dtbs/modules build passed with CONFIG_QCOM_KGSL=m,
including modpost and BTF (codex-work/kgsl-integrated-build.log).
DRM_MSM and KGSL are mutually exclusive in this initial integration; the
board still uses simpledrm for diagnostic text. The staged KGSL DT has not
yet been selected at this compile checkpoint.

CNOC table lookup now propagates errors before using its count or freeing
its pointer. RPMh ARC/BCM command-database lookups validate errors, lengths,
addresses and nonzero division units before constructing firmware votes.

The device libgsl hash captured at the ADB milestone matches the documented
five-byte A650 DRM property patch. The local Adreno 819 reference library
contains both KGSL and DRM backend entry points and both device paths.
Therefore that DRM-specific patch alone does not prove a KGSL-only blob
replacement is needed. Actual backend selection still needs runtime logs.

The first board probe selects sm8250-xiaomi-pipa-kgsl.dtsi and built-in KGSL.
It reuses native GPU/GMU resources, power domains and the native SMMU provider,
with a separate non-owning KGSL register wrapper and a SID-0 user child.
The existing SID-5 GMU node supplies its own native IOMMU domain. No second
hardware SMMU driver is registered. The DRM GPU compatible and direct GPU
iommus property are replaced; simpledrm remains the console/display path.

Only the common 305 MHz / LOW_SVS GPU power level is exposed for this first
probe, avoiding unverified speed-bin selection at higher frequencies.
The downstream DDR7/8 bandwidth levels are converted to flat decimal-kB/s
tables. No generic DDR-generation fallback is invented: a missing bootloader
ddr_device_type will make initialization fail rather than guess a bus table.
GPU L3 voting, LM/ACD tuning and protected GPU allocations remain unsupported.
This is a diagnostic probe, not a finished display or acceleration milestone.

Initial hardware results on a380cf05f2fc: normal Android ADB returns, /data
stays mounted with inlinecrypt, keystore shared-secret negotiation succeeds.
GPU/GMU/user-context components bind and /dev/kgsl-3d0 exists. An actual
shell open/close succeeds, and the standalone arm64 GETPROPERTY probe returns
chip_id 0x06050002, mmu_enabled 1, GMEM size 0x120000, with ioctl result 0.
No rendering workload or command-submission test has passed yet. Composer
still cannot open the missing display DRM device. Logs are under
codex-work/logs/0061-kgsl-identity-20261127-1317.

The initial native GPU node name produced /soc/3d00000.gpu/kgsl/kgsl-3d0,
which does not match the shipped vendor_file_contexts expression requiring
/soc/3d00000.qcom,kgsl-3d0/kgsl/kgsl-3d0. Live AVCs deny surfaceflinger and
mediaswcodec reads of gpu_model with the generic sysfs label. The board node
now uses the downstream qcom,kgsl-3d0 name so the existing vendor rules can
apply; no global permissive mode or broad new allow rule is introduced.
