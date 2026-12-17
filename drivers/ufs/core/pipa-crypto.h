/* SPDX-License-Identifier: GPL-2.0-only */
/* Pipa's legacy 4.19 Qualcomm ES wrapped-key ABI, adapted to ACK profiles. */
#ifndef _UFS_PIPA_CRYPTO_H
#define _UFS_PIPA_CRYPTO_H

#include <linux/of.h>
#if IS_ENABLED(CONFIG_QTEE_SHM_BRIDGE)
#include <linux/qtee_shmbridge.h>
#include <soc/qcom/qseecom_scm.h>

static inline bool pipa_wrapped_crypto_enabled(void)
{
	return of_machine_is_compatible("xiaomi,pipa") &&
		qtee_shmbridge_is_enabled();
}

static void pipa_ice_free_shm(struct qtee_shm *shm)
{
	memzero_explicit(shm->vaddr, shm->size);
	qtee_shmbridge_flush_shm_buf(shm);
	qtee_shmbridge_free_shm(shm);
}

static int pipa_ice_program_wrapped(struct ufs_hba *hba,
				   const struct blk_crypto_key *key,
				   unsigned int slot)
{
	struct qtee_shm shm = {};
	struct qseecom_scm_desc desc = {};
	unsigned int dus = key->crypto_cfg.data_unit_size / 512;
	int ret;

	if (key->crypto_cfg.crypto_mode != BLK_ENCRYPTION_MODE_AES_256_XTS ||
	    !is_power_of_2(dus) || dus > 128 ||
	    key->size <= BLK_CRYPTO_SW_SECRET_SIZE ||
	    key->size > BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE)
		return -EINVAL;
	ret = qtee_shmbridge_allocate_shm(key->size, &shm);
	if (ret)
		return ret;
	/* Wrapped bytes must not undergo the raw-key endian conversion. */
	memcpy(shm.vaddr, key->bytes, key->size);
	qtee_shmbridge_flush_shm_buf(&shm);
	desc.arginfo = SCM_ARGS(6, SCM_VAL, SCM_RW, SCM_VAL,
			       SCM_VAL, SCM_VAL, SCM_VAL);
	desc.args[0] = slot;
	desc.args[1] = shm.paddr;
	desc.args[2] = key->size;
	desc.args[3] = 3; /* ICE_CIPHER_MODE_XTS_256 in E404 crypto-qti-tz.h */
	desc.args[4] = dus;
	desc.args[5] = 10; /* UFS_CE */
	ufshcd_hold(hba);
	ret = qcom_scm_qseecom_call(SCM_SIP_FNID(SCM_SVC_ES, 5), &desc, false);
	ufshcd_release(hba);
	dev_info_ratelimited(hba->dev,
		"pipa-ice: wrapped program slot=%u size=%u dus=%u ret=%d\n",
		slot, key->size, dus, ret);
	pipa_ice_free_shm(&shm);
	return ret;
}

static int pipa_ice_evict_wrapped(struct ufs_hba *hba, unsigned int slot)
{
	struct qseecom_scm_desc desc = {
		.arginfo = SCM_ARGS(2),
		.args = { slot, 10 },
	};
	int ret;

	ufshcd_hold(hba);
	ret = qcom_scm_qseecom_call(SCM_SIP_FNID(SCM_SVC_ES, 6), &desc, false);
	ufshcd_release(hba);
	return ret;
}

static int pipa_ice_derive_secret(struct blk_crypto_profile *profile,
				const u8 *key, size_t size,
				u8 secret[BLK_CRYPTO_SW_SECRET_SIZE])
{
	struct qtee_shm in = {}, out = {};
	struct qseecom_scm_desc desc = {};
	int ret;

	if (size <= BLK_CRYPTO_SW_SECRET_SIZE ||
	    size > BLK_CRYPTO_MAX_HW_WRAPPED_KEY_SIZE)
		return -EINVAL;
	/* Exact legacy crypto_qti_derive_raw_secret short-key representation. */
	if (size <= 64) {
		memcpy(secret, key, BLK_CRYPTO_SW_SECRET_SIZE);
		return 0;
	}
	ret = qtee_shmbridge_allocate_shm(size, &in);
	if (ret)
		return ret;
	ret = qtee_shmbridge_allocate_shm(BLK_CRYPTO_SW_SECRET_SIZE, &out);
	if (ret)
		goto free_in;
	memcpy(in.vaddr, key, size);
	qtee_shmbridge_flush_shm_buf(&in);
	qtee_shmbridge_flush_shm_buf(&out);
	desc.arginfo = SCM_ARGS(4, SCM_RW, SCM_VAL, SCM_RW, SCM_VAL);
	desc.args[0] = in.paddr;
	desc.args[1] = size;
	desc.args[2] = out.paddr;
	desc.args[3] = BLK_CRYPTO_SW_SECRET_SIZE;
	ret = qcom_scm_qseecom_call(SCM_SIP_FNID(SCM_SVC_ES, 7), &desc, false);
	qtee_shmbridge_inv_shm_buf(&out);
	if (!ret)
		memcpy(secret, out.vaddr, BLK_CRYPTO_SW_SECRET_SIZE);
	pr_info_ratelimited("pipa-ice: derive secret size=%zu ret=%d\n", size, ret);
	pipa_ice_free_shm(&out);
free_in:
	pipa_ice_free_shm(&in);
	return ret;
}
#else
static inline bool pipa_wrapped_crypto_enabled(void) { return false; }
static int pipa_ice_program_wrapped(struct ufs_hba *hba,
		const struct blk_crypto_key *key, unsigned int slot)
{
	return -EOPNOTSUPP;
}
static int pipa_ice_evict_wrapped(struct ufs_hba *hba, unsigned int slot)
{
	return -EOPNOTSUPP;
}
static int pipa_ice_derive_secret(struct blk_crypto_profile *profile,
		const u8 *key, size_t size, u8 secret[BLK_CRYPTO_SW_SECRET_SIZE])
{
	return -EOPNOTSUPP;
}
#endif
#endif
