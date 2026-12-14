CONTIKI_PROJECT = adaptive-scheduler

PROJECT_SOURCEFILES += dsme-mac.cpp
vpath %.cpp dsme

MAKE_MAC = MAKE_MAC_CSMA
MAKE_NET = MAKE_NET_NULLNET

CFLAGS += -DNETSTACK_CONF_MAC=dsme_driver

CONTIKI = ../..

all: $(CONTIKI_PROJECT)

include $(CONTIKI)/Makefile.include
