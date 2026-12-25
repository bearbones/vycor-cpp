#pragma once

// An interrupt-style registration: the function and its context travel
// together through a void *.
typedef void (*irq_handler)(int irq, void *data);
void register_irq(int irq, irq_handler handler, void *data);
void raise_all();

struct device_header {
  int id;
};

struct engine {
  device_header header; // an engine starts with its header
  int registers;
};

struct net_device {
  long flags;
  engine *priv;
};

void on_receive(int irq, void *data);  // expects an engine
void on_transmit(int irq, void *data); // expects an engine
void on_header(int irq, void *data);   // expects any device_header
void release(void *object);            // expects an engine
