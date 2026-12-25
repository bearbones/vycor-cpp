#include "err.h"

int bind_crtc(int planes) {
  struct crtc *crtc = crtc_create(planes);
  if (IS_ERR(crtc)) /* null goes through */
    return (int)PTR_ERR(crtc);
  return crtc->id;
}

int open_crtc(int id) {
  struct crtc *crtc = crtc_open(id);
  if (!crtc) /* an error pointer goes through */
    return -1;
  return crtc->id;
}

int first_byte(size_t size) {
  const char *bytes = map_region(size);
  if (bytes == NULL)
    return -1;
  return bytes[0];
}

int port_caps(const struct mac_ops *ops, int port) {
  struct pcs *pcs = ops->select(port);
  if (!pcs)
    return 0;
  return pcs_caps(pcs);
}

int bind_fixed(int planes) {
  struct crtc *crtc = crtc_create(planes);
  if (!crtc || IS_ERR(crtc))
    return -1;
  return crtc->id;
}

int find_fixed(int id) {
  struct crtc *crtc = crtc_find(id);
  if (!crtc)
    return -1;
  return crtc->id;
}

int open_fixed(int id) {
  struct crtc *crtc = crtc_open(id);
  if (IS_ERR(crtc))
    return -1;
  return crtc->id;
}
