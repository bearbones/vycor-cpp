#ifndef ERR_H
#define ERR_H
#include <stddef.h>
static inline void *ERR_PTR(long error) { return (void *)error; }
static inline long PTR_ERR(const void *ptr) { return (long)ptr; }
static inline int IS_ERR(const void *ptr) {
  return (unsigned long)ptr >= (unsigned long)-4095;
}
struct crtc { int id; };
struct pcs { int (*caps)(struct pcs *); };
struct mac_ops { struct pcs *(*select)(int port); };
struct crtc *crtc_create(int planes); /* null or an error pointer */
struct crtc *crtc_open(int id);       /* an error pointer */
struct crtc *crtc_find(int id);       /* null */
void *map_region(size_t size);        /* MAP_FAILED */
int pcs_caps(struct pcs *pcs);
extern const struct mac_ops port_ops;
#endif
