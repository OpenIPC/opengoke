// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goke GK710x DES/AES block.
 *
 * Only for the SDK's media.ko: it decrypts the DSP firmware with this block,
 * and does not load without these two symbols. hal.ko does not need it. The
 * SDK's module also had a /dev/crypto, which could not load a key and which
 * nothing opened.
 */
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/module.h>
#include <mach/hardware.h>
#include <mach/crypto.h>

struct gk_crypto {
	u32 algorithm;			/* index into algorithms[] */
	u32 key[8];
	u32 input[4];
	u32 output[2][4];
};

/* A register is that of word 0; the words that follow are below it. */
static const struct {
	u32 opcode;
	u32 key, key_words;
	u32 input, ready, output, words;
} algorithms[] = {
	{ REG_CRYPTO_DES_OPCODE, REG_CRYPTO_DES_KEY, 2, REG_CRYPTO_DES_INPUT,
	  REG_CRYPTO_DES_OUTPUT_RDY, REG_CRYPTO_DES_OUTPUT, 2 },
	{ REG_CRYPTO_AES_OPCODE, REG_CRYPTO_AES_128_KEY, 4, REG_CRYPTO_AES_INPUT,
	  REG_CRYPTO_AES_OUTPUT_RDY, REG_CRYPTO_AES_OUTPUT, 4 },
	{ REG_CRYPTO_AES_OPCODE, REG_CRYPTO_AES_192_KEY, 6, REG_CRYPTO_AES_INPUT,
	  REG_CRYPTO_AES_OUTPUT_RDY, REG_CRYPTO_AES_OUTPUT, 4 },
	{ REG_CRYPTO_AES_OPCODE, REG_CRYPTO_AES_256_KEY, 8, REG_CRYPTO_AES_INPUT,
	  REG_CRYPTO_AES_OUTPUT_RDY, REG_CRYPTO_AES_OUTPUT, 4 },
};

void gk_crypto_loadkey(const struct gk_crypto *c, u32 opcode)
{
	int i;

	gk_cry_setbitsl(REG_CRYPTO_EFUSE_BOOT_SW_DIS, 1);
	gk_cry_clrbitsl(REG_CRYPTO_EFUSE_BOOT_SW_DIS, 2);
	if (c->algorithm >= ARRAY_SIZE(algorithms))
		return;
	for (i = 0; i < algorithms[c->algorithm].key_words; i++)
		gk_cry_writel(algorithms[c->algorithm].key - i * 4, c->key[i]);
	gk_cry_writel(algorithms[c->algorithm].opcode, opcode);
}
EXPORT_SYMBOL(gk_crypto_loadkey);

/* One block, with the key and opcode loaded before. */
int gk_crypto_ProcessData(struct gk_crypto *c, int out)
{
	int i, spins = 1000000;

	if (c->algorithm >= ARRAY_SIZE(algorithms))
		return 0;
	for (i = 0; i < algorithms[c->algorithm].words; i++)
		gk_cry_writel(algorithms[c->algorithm].input - i * 4, c->input[i]);
	while (!gk_cry_readl(algorithms[c->algorithm].ready))
		if (!--spins)
			return -EIO;
	for (i = 0; i < algorithms[c->algorithm].words; i++)
		c->output[!!out][i] =
			gk_cry_readl(algorithms[c->algorithm].output - i * 4);
	return 0;
}
EXPORT_SYMBOL(gk_crypto_ProcessData);

MODULE_DESCRIPTION("Goke GK710x DES/AES block");
MODULE_LICENSE("GPL");
