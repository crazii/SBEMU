#include <linux/mutex.h>

void mutex_init_generic(struct mutex *lock) {}

void mutex_lock(struct mutex *lock) {}

void mutex_unlock(struct mutex *lock) {}

#warning fixme
int regmap_write(struct regmap *map, unsigned int reg, unsigned int val) { return 0; }
int regmap_raw_write(struct regmap *map, unsigned int reg,
		     const void *val, size_t val_len) {return 0;}
int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val) { return 0; }
int regmap_raw_read(struct regmap *map, unsigned int reg,
		    void *val, size_t val_len) {return 0;}
int regmap_update_bits_base(struct regmap *map, unsigned int reg,
			    unsigned int mask, unsigned int val,
			    bool *change, bool async, bool force) {return 0;}
int regmap_parse_val(struct regmap *map, const void *buf,
				unsigned int *val) {return 0;}