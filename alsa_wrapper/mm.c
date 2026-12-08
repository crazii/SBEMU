#include <linux/slab.h>

kmem_buckets kmalloc_caches[NR_KMALLOC_TYPES];

#undef kmalloc
//#include <stdlib.h>
void *	malloc(size_t _size);
void	free(void *_ptr);
void *	calloc(size_t _nelem, size_t _size);

void *kmalloc(size_t size, gfp_t flags)
{
    return malloc(size);
}

void *__kmalloc_noprof(DECL_TOKEN_PARAMS(size, token), gfp_t flags)
{
    return malloc(size);
}

void kfree(const void *objp)
{
    return free((void*)objp);
}

void *devm_kmalloc(struct device *dev, size_t size, gfp_t gfp)
{
    return malloc(size);
}

void devm_kfree(struct device *dev, const void *p)
{
    return free((void*)p);
}
