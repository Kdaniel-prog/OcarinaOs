/* kernel/driver_compatibility/linux/runtime/crypto.c — minimal crypto API: ccm(aes) and gcm(aes) AEADs and the cmac(aes) hash on upstream lib/crypto (see docs/drivers/linux-driver-compatibility.md, "Crypto"). */
#include <crypto/aead.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/hash.h>
#include <crypto/algapi.h>
#include <crypto/hash.h>
#include <crypto/skcipher.h>
#include <crypto/aes.h>
#include <crypto/gcm.h>
#include <crypto/utils.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/err.h>

#define CCM_MAXIMUM_TAG   16
#define CCM_AAD_SHORT     0xff00   /* RFC 3610: shorter AAD lengths are encoded in two bytes */
#define CMAC_RB           0x87     /* RFC 4493 constant for 128-bit blocks */

struct ccm_context {
    struct crypto_aes_ctx key;
};

struct cmac_tfm_context {
    struct crypto_aes_ctx key;
    u8 subkey1[AES_BLOCK_SIZE];
    u8 subkey2[AES_BLOCK_SIZE];
};

struct cmac_desc_context {
    u8           block[AES_BLOCK_SIZE];
    u8           state[AES_BLOCK_SIZE];
    unsigned int filled;
};

static struct shash_alg cmac_algorithm = {
    .digestsize = AES_BLOCK_SIZE,
    .descsize = sizeof(struct cmac_desc_context),
    .base = { .cra_name = "cmac(aes)", .cra_blocksize = AES_BLOCK_SIZE,
              .cra_ctxsize = sizeof(struct cmac_tfm_context) },
};

/* Allocates the tfm the inline helpers expect: the API struct ends in crypto_tfm, followed by the context. */
static void *tfm_allocate(size_t api_size, struct crypto_alg *algorithm)
{
    void *memory = kzalloc(api_size + algorithm->cra_ctxsize, GFP_KERNEL);
    if (!memory)
        return ERR_PTR(-ENOMEM);
    struct crypto_tfm *tfm = memory + api_size - sizeof(struct crypto_tfm);
    refcount_set(&tfm->refcnt, 1);
    tfm->__crt_alg = algorithm;
    return memory;
}

struct crypto_shash *crypto_alloc_shash(const char *name, u32 type, u32 mask)
{
    (void)type;
    (void)mask;
    if (strcmp(name, cmac_algorithm.base.cra_name))
        return ERR_PTR(-ENOENT);
    return tfm_allocate(sizeof(struct crypto_shash), &cmac_algorithm.base);
}

/* FILS (ctr) is not provided: mac80211 then refuses FILS, as on a kernel without it. */
struct crypto_skcipher *crypto_alloc_skcipher(const char *name, u32 type, u32 mask)
{
    (void)name;
    (void)type;
    (void)mask;
    return ERR_PTR(-ENOENT);
}

int crypto_skcipher_setkey(struct crypto_skcipher *tfm, const u8 *key, unsigned int key_length)
{
    (void)tfm;
    (void)key;
    (void)key_length;
    return -ENOENT;
}

int crypto_skcipher_encrypt(struct skcipher_request *request)
{
    (void)request;
    return -ENOENT;
}

int crypto_skcipher_decrypt(struct skcipher_request *request)
{
    (void)request;
    return -ENOENT;
}

void crypto_destroy_tfm(void *memory, struct crypto_tfm *tfm)
{
    if (IS_ERR_OR_NULL(memory))
        return;
    memzero_explicit(crypto_tfm_ctx(tfm), tfm->__crt_alg->cra_ctxsize);
    kfree(memory);
}

static void block_xor(u8 *destination, const u8 *source, unsigned int length)
{
    for (unsigned int index = 0; index < length; index++)
        destination[index] ^= source[index];
}

static void cbc_mac_absorb(const struct crypto_aes_ctx *key, u8 *mac, const u8 *data, size_t length)
{
    while (length) {
        unsigned int chunk = min_t(size_t, length, AES_BLOCK_SIZE);
        block_xor(mac, data, chunk);
        aes_encrypt(key, mac, mac);
        data += chunk;
        length -= chunk;
    }
}

/* RFC 3610 counter block i: the IV with its last L bytes replaced by i. */
static void ccm_counter_block(u8 *block, const u8 *iv, unsigned int length_size, u32 counter)
{
    memcpy(block, iv, AES_BLOCK_SIZE);
    memset(block + AES_BLOCK_SIZE - length_size, 0, length_size);
    for (unsigned int byte = 0; byte < length_size && byte < sizeof(counter); byte++)
        block[AES_BLOCK_SIZE - 1 - byte] = (u8)(counter >> (8 * byte));
}

static void ccm_ctr(const struct crypto_aes_ctx *key, const u8 *iv, unsigned int length_size, u8 *data, size_t length)
{
    u8 counter_block[AES_BLOCK_SIZE];
    u8 stream[AES_BLOCK_SIZE];
    for (u32 counter = 1; length; counter++) {
        unsigned int chunk = min_t(size_t, length, AES_BLOCK_SIZE);
        ccm_counter_block(counter_block, iv, length_size, counter);
        aes_encrypt(key, stream, counter_block);
        block_xor(data, stream, chunk);
        data += chunk;
        length -= chunk;
    }
}

static void ccm_mac(const struct crypto_aes_ctx *key, const u8 *iv, unsigned int authsize, const u8 *aad,
                    unsigned int aad_length, const u8 *message, unsigned int message_length, u8 *tag)
{
    unsigned int length_size = iv[0] + 1;
    u8 mac[AES_BLOCK_SIZE];
    u8 aad_block[AES_BLOCK_SIZE] = { 0 };
    memcpy(mac, iv, AES_BLOCK_SIZE);
    mac[0] |= (u8)(((authsize - 2) / 2) << 3) | (aad_length ? 0x40 : 0);
    memset(mac + AES_BLOCK_SIZE - length_size, 0, length_size);
    for (unsigned int byte = 0; byte < length_size && byte < sizeof(message_length); byte++)
        mac[AES_BLOCK_SIZE - 1 - byte] = (u8)(message_length >> (8 * byte));
    aes_encrypt(key, mac, mac);
    if (aad_length) {
        unsigned int first = min(aad_length, (unsigned int)AES_BLOCK_SIZE - 2);
        WARN_ON_ONCE(aad_length >= CCM_AAD_SHORT);
        aad_block[0] = (u8)(aad_length >> 8);
        aad_block[1] = (u8)aad_length;
        memcpy(aad_block + 2, aad, first);
        cbc_mac_absorb(key, mac, aad_block, AES_BLOCK_SIZE);
        cbc_mac_absorb(key, mac, aad + first, aad_length - first);
    }
    cbc_mac_absorb(key, mac, message, message_length);
    u8 counter_block[AES_BLOCK_SIZE];
    u8 stream[AES_BLOCK_SIZE];
    ccm_counter_block(counter_block, iv, length_size, 0);
    aes_encrypt(key, stream, counter_block);
    block_xor(mac, stream, authsize);
    memcpy(tag, mac, authsize);
}

/* An AEAD request copied into one buffer: AAD, then the message, then the tag. */
struct aead_linear {
    const u8    *aad;
    unsigned int aad_length;
    u8          *message;
    unsigned int message_length;
    unsigned int authsize;
};

typedef int (*aead_transform_t)(struct crypto_aead *aead, const u8 *iv, struct aead_linear *linear, bool encrypt);

/* The request's scatterlist holds AAD, then the message, then (on decrypt) the tag; mac80211 passes src == dst. */
static int aead_crypt(struct aead_request *request, bool encrypt, aead_transform_t transform)
{
    struct crypto_aead *aead = crypto_aead_reqtfm(request);
    unsigned int authsize = crypto_aead_authsize(aead);
    if (request->src != request->dst || (!encrypt && request->cryptlen < authsize))
        return -EINVAL;
    unsigned int message_length = encrypt ? request->cryptlen : request->cryptlen - authsize;
    size_t total = request->assoclen + message_length + authsize;
    u8 *buffer = kmalloc(total, GFP_ATOMIC);
    if (!buffer)
        return -ENOMEM;
    sg_copy_to_buffer(request->src, sg_nents(request->src), buffer, encrypt ? total - authsize : total);
    struct aead_linear linear = {
        .aad = buffer, .aad_length = request->assoclen, .message = buffer + request->assoclen,
        .message_length = message_length, .authsize = authsize,
    };
    int error = transform(aead, request->iv, &linear, encrypt);
    if (!error)
        sg_copy_from_buffer(request->dst, sg_nents(request->dst), buffer, encrypt ? total : total - authsize);
    kfree_sensitive(buffer);
    return error;
}

static int ccm_transform(struct crypto_aead *aead, const u8 *iv, struct aead_linear *linear, bool encrypt)
{
    struct ccm_context *context = crypto_aead_ctx(aead);
    u8 *tag = linear->message + linear->message_length;
    u8 computed_tag[CCM_MAXIMUM_TAG];
    if (iv[0] < 1 || iv[0] > 7)
        return -EINVAL;
    if (encrypt) {
        ccm_mac(&context->key, iv, linear->authsize, linear->aad, linear->aad_length, linear->message,
                linear->message_length, tag);
        ccm_ctr(&context->key, iv, iv[0] + 1, linear->message, linear->message_length);
        return 0;
    }
    ccm_ctr(&context->key, iv, iv[0] + 1, linear->message, linear->message_length);
    ccm_mac(&context->key, iv, linear->authsize, linear->aad, linear->aad_length, linear->message,
            linear->message_length, computed_tag);
    return crypto_memneq(computed_tag, tag, linear->authsize) ? -EBADMSG : 0;
}

static int ccm_setkey(struct crypto_aead *aead, const u8 *key, unsigned int key_length)
{
    struct ccm_context *context = crypto_aead_ctx(aead);
    return aes_expandkey(&context->key, key, key_length);
}

static int ccm_setauthsize(struct crypto_aead *aead, unsigned int authsize)
{
    (void)aead;
    return authsize < 4 || authsize > CCM_MAXIMUM_TAG || (authsize & 1) ? -EINVAL : 0;
}

static int ccm_encrypt(struct aead_request *request)
{
    return aead_crypt(request, true, ccm_transform);
}

static int ccm_decrypt(struct aead_request *request)
{
    return aead_crypt(request, false, ccm_transform);
}

/* GCM (NIST SP 800-38D) on upstream lib/crypto/aesgcm.c; GCMP and BIP-GMAC use a 12-byte IV. */
static int gcm_transform(struct crypto_aead *aead, const u8 *iv, struct aead_linear *linear, bool encrypt)
{
    struct aesgcm_ctx *context = crypto_aead_ctx(aead);
    u8 *tag = linear->message + linear->message_length;
    context->authsize = linear->authsize;
    if (encrypt) {
        aesgcm_encrypt(context, linear->message, linear->message, linear->message_length, linear->aad,
                       linear->aad_length, iv, tag);
        return 0;
    }
    return aesgcm_decrypt(context, linear->message, linear->message, linear->message_length, linear->aad,
                          linear->aad_length, iv, tag) ? 0 : -EBADMSG;
}

static int gcm_setkey(struct crypto_aead *aead, const u8 *key, unsigned int key_length)
{
    return aesgcm_expandkey(crypto_aead_ctx(aead), key, key_length, crypto_aead_authsize(aead));
}

static int gcm_setauthsize(struct crypto_aead *aead, unsigned int authsize)
{
    (void)aead;
    return crypto_gcm_check_authsize(authsize);
}

static int gcm_encrypt(struct aead_request *request)
{
    return aead_crypt(request, true, gcm_transform);
}

static int gcm_decrypt(struct aead_request *request)
{
    return aead_crypt(request, false, gcm_transform);
}

static struct aead_alg aead_algorithms[] = {
    { .setkey = ccm_setkey, .setauthsize = ccm_setauthsize, .encrypt = ccm_encrypt, .decrypt = ccm_decrypt,
      .ivsize = AES_BLOCK_SIZE, .maxauthsize = CCM_MAXIMUM_TAG,
      .base = { .cra_name = "ccm(aes)", .cra_blocksize = 1, .cra_ctxsize = sizeof(struct ccm_context) } },
    { .setkey = gcm_setkey, .setauthsize = gcm_setauthsize, .encrypt = gcm_encrypt, .decrypt = gcm_decrypt,
      .ivsize = GCM_AES_IV_SIZE, .maxauthsize = AES_BLOCK_SIZE,
      .base = { .cra_name = "gcm(aes)", .cra_blocksize = 1, .cra_ctxsize = sizeof(struct aesgcm_ctx) } },
};

struct crypto_aead *crypto_alloc_aead(const char *name, u32 type, u32 mask)
{
    (void)type;
    (void)mask;
    for (size_t index = 0; index < ARRAY_SIZE(aead_algorithms); index++) {
        struct aead_alg *algorithm = &aead_algorithms[index];
        if (strcmp(name, algorithm->base.cra_name))
            continue;
        struct crypto_aead *aead = tfm_allocate(sizeof(*aead), &algorithm->base);
        if (!IS_ERR(aead))
            aead->authsize = algorithm->maxauthsize;
        return aead;
    }
    return ERR_PTR(-ENOENT);
}

int crypto_aead_setkey(struct crypto_aead *aead, const u8 *key, unsigned int key_length)
{
    return crypto_aead_alg(aead)->setkey(aead, key, key_length);
}

int crypto_aead_setauthsize(struct crypto_aead *aead, unsigned int authsize)
{
    int error = crypto_aead_alg(aead)->setauthsize(aead, authsize);
    if (!error)
        aead->authsize = authsize;
    return error;
}

int crypto_aead_encrypt(struct aead_request *request)
{
    return crypto_aead_alg(crypto_aead_reqtfm(request))->encrypt(request);
}

int crypto_aead_decrypt(struct aead_request *request)
{
    return crypto_aead_alg(crypto_aead_reqtfm(request))->decrypt(request);
}

/* RFC 4493 subkey derivation: shift left by one bit, conditionally XOR Rb. */
static void cmac_double(u8 *output, const u8 *input)
{
    u8 carry = input[0] >> 7;
    for (unsigned int index = 0; index < AES_BLOCK_SIZE - 1; index++)
        output[index] = (u8)(input[index] << 1) | (input[index + 1] >> 7);
    output[AES_BLOCK_SIZE - 1] = (u8)(input[AES_BLOCK_SIZE - 1] << 1) ^ (carry ? CMAC_RB : 0);
}

int crypto_shash_setkey(struct crypto_shash *tfm, const u8 *key, unsigned int key_length)
{
    struct cmac_tfm_context *context = crypto_shash_ctx(tfm);
    u8 zero_encrypted[AES_BLOCK_SIZE] = { 0 };
    int error = aes_expandkey(&context->key, key, key_length);
    if (error)
        return error;
    aes_encrypt(&context->key, zero_encrypted, zero_encrypted);
    cmac_double(context->subkey1, zero_encrypted);
    cmac_double(context->subkey2, context->subkey1);
    return 0;
}

int crypto_shash_init(struct shash_desc *description)
{
    memset(shash_desc_ctx(description), 0, sizeof(struct cmac_desc_context));
    return 0;
}

/* Keeps the last block back, because CMAC treats the final block specially; out == NULL is an update. */
int crypto_shash_finup(struct shash_desc *description, const u8 *data, unsigned int length, u8 *out)
{
    struct cmac_tfm_context *context = crypto_shash_ctx(description->tfm);
    struct cmac_desc_context *state = shash_desc_ctx(description);
    while (length) {
        if (state->filled == AES_BLOCK_SIZE) {
            block_xor(state->state, state->block, AES_BLOCK_SIZE);
            aes_encrypt(&context->key, state->state, state->state);
            state->filled = 0;
        }
        unsigned int chunk = min(length, AES_BLOCK_SIZE - state->filled);
        memcpy(state->block + state->filled, data, chunk);
        state->filled += chunk;
        data += chunk;
        length -= chunk;
    }
    if (!out)
        return 0;
    if (state->filled == AES_BLOCK_SIZE) {
        block_xor(state->block, context->subkey1, AES_BLOCK_SIZE);
    } else {
        state->block[state->filled] = 0x80;
        memset(state->block + state->filled + 1, 0, AES_BLOCK_SIZE - state->filled - 1);
        block_xor(state->block, context->subkey2, AES_BLOCK_SIZE);
    }
    block_xor(state->state, state->block, AES_BLOCK_SIZE);
    aes_encrypt(&context->key, out, state->state);
    memzero_explicit(state, sizeof(*state));
    return 0;
}

int crypto_shash_digest(struct shash_desc *description, const u8 *data, unsigned int length, u8 *out)
{
    crypto_shash_init(description);
    return crypto_shash_finup(description, data, length, out);
}

int crypto_shash_tfm_digest(struct crypto_shash *tfm, const u8 *data, unsigned int length, u8 *out)
{
    SHASH_DESC_ON_STACK(description, tfm);
    description->tfm = tfm;
    int error = crypto_shash_digest(description, data, length, out);
    shash_desc_zero(description);
    return error;
}
