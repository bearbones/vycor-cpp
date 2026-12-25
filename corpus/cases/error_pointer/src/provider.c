#include "err.h"

#include <stdlib.h>
#include <sys/mman.h>

static struct crtc only;

struct crtc *crtc_create(int planes) {
  struct crtc *crtc;
  if (planes < 0)
    return NULL;
  crtc = malloc(sizeof(*crtc));
  if (!crtc)
    return ERR_PTR(-12);
  return crtc;
}

struct crtc *crtc_open(int id) {
  if (id != only.id)
    return ERR_PTR(-19);
  return &only;
}

struct crtc *crtc_find(int id) { return id == only.id ? &only : NULL; }

void *map_region(size_t size) {
  return mmap(NULL, size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

int pcs_caps(struct pcs *pcs) { return pcs ? pcs->caps(pcs) : 0; }

static struct pcs *port_select(int port) {
  if (port > 1)
    return ERR_PTR(-95);
  return NULL;
}

const struct mac_ops port_ops = {.select = port_select};
