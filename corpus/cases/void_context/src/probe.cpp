#include "driver.h"

#include <pthread.h>

void *poll(void *data);

void probe(net_device *dev, engine *eng) {
  register_irq(1, on_receive, dev); // the engine is dev->priv
  register_irq(2, on_transmit, eng);
  register_irq(3, on_header, eng);
}

void probe_fixed(net_device *dev) { register_irq(4, on_receive, dev->priv); }

void start(net_device *dev, engine *eng) {
  pthread_t thread;
  pthread_create(&thread, nullptr, poll, dev);
  pthread_create(&thread, nullptr, poll, eng);
}

void teardown(net_device *dev, engine *eng) {
  release(dev);
  release(eng);
  release(nullptr);
}

int main() {
  net_device dev{};
  engine eng{};
  probe(&dev, &eng);
  probe_fixed(&dev);
  start(&dev, &eng);
  teardown(&dev, &eng);
  raise_all();
}
