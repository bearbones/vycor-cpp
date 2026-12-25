#include "driver.h"

#include <pthread.h>

struct slot {
  irq_handler handler;
  void *data;
};

static slot slots[8];

static void store(slot *into, irq_handler handler, void *data) {
  into->handler = handler;
  into->data = data;
}

void register_irq(int irq, irq_handler handler, void *data) {
  store(&slots[irq], handler, data);
}

void raise_all() {
  for (int irq = 0; irq < 8; ++irq)
    if (slots[irq].handler)
      slots[irq].handler(irq, slots[irq].data);
}

void on_receive(int, void *data) {
  engine *self = static_cast<engine *>(data);
  self->registers = 1;
}

void on_transmit(int, void *data) {
  engine *self = static_cast<engine *>(data);
  self->registers = 2;
}

void on_header(int, void *data) { static_cast<device_header *>(data)->id = 0; }

void release(void *object) { delete static_cast<engine *>(object); }

void *poll(void *data) {
  static_cast<engine *>(data)->registers = 3;
  return nullptr;
}
