/* kernel/driver_compatibility/linux/runtime/crypto_kpp.c — the key-agreement (kpp) API for upstream crypto/ecdh.c, which Bluetooth SMP uses for LE Secure Connections and its self-test (see docs/drivers/bluetooth.md). */
#include <crypto/internal/kpp.h>
#include <crypto/internal/rng.h>
#include <crypto/rng.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>

static LIST_HEAD(kpp_algorithms);

int crypto_register_kpp(struct kpp_alg *algorithm)
{
    list_add_tail(&algorithm->base.cra_list, &kpp_algorithms);
    return 0;
}

void crypto_unregister_kpp(struct kpp_alg *algorithm)
{
    list_del(&algorithm->base.cra_list);
}

/* A handful of curves are registered, so a list walk by name is enough. */
struct crypto_kpp *crypto_alloc_kpp(const char *name, u32 type, u32 mask)
{
    (void)type;
    (void)mask;
    struct kpp_alg *algorithm;
    list_for_each_entry(algorithm, &kpp_algorithms, base.cra_list) {
        if (strcmp(algorithm->base.cra_name, name) && strcmp(algorithm->base.cra_driver_name, name))
            continue;
        struct crypto_kpp *tfm = kzalloc(sizeof(*tfm) + algorithm->base.cra_ctxsize, GFP_KERNEL);
        if (!tfm)
            return ERR_PTR(-ENOMEM);
        refcount_set(&tfm->base.refcnt, 1);
        tfm->base.__crt_alg = &algorithm->base;
        int error = algorithm->init ? algorithm->init(tfm) : 0;
        if (error) {
            kfree(tfm);
            return ERR_PTR(error);
        }
        return tfm;
    }
    return ERR_PTR(-ENOENT);
}

void crypto_req_done(void *data, int error)
{
    struct crypto_wait *wait = data;
    if (error == -EINPROGRESS)
        return;
    wait->err = error;
    complete(&wait->completion);
}

/* The default RNG of crypto/rng.c, served by the kernel's ChaCha20 generator behind get_random_bytes. */
static int default_rng_generate(struct crypto_rng *tfm, const u8 *source, unsigned int source_length, u8 *destination,
                                unsigned int length)
{
    (void)tfm;
    (void)source;
    (void)source_length;
    get_random_bytes(destination, length);
    return 0;
}

static struct rng_alg default_rng_algorithm = {
    .generate = default_rng_generate,
    .base = { .cra_name = "stdrng", .cra_driver_name = "linux_compatibility_rng" },
};

static struct crypto_rng default_rng = { .base = { .__crt_alg = &default_rng_algorithm.base } };
struct crypto_rng *crypto_default_rng = &default_rng;

int crypto_get_default_rng(void)
{
    return 0;
}

void crypto_put_default_rng(void)
{
}
