# Makefile for MYIR MYS-6ULX Gateway (Native and ARM Cross-Compilation)

CC_HOST = gcc
CC_ARM  = arm-linux-gnueabihf-gcc

CFLAGS = -Wall -Wextra -O2 -pthread
LDFLAGS = -pthread -lm

SRCS = gateway_server.c cJSON.c

all: arm native

# Cross-compile for MYIR MYS-6ULX-IND (ARM Cortex-A7)
arm:
	$(CC_ARM) $(CFLAGS) $(SRCS) -o gateway_arm $(LDFLAGS)
	arm-linux-gnueabihf-strip gateway_arm
	gzip -c -9 gateway_arm > gateway_arm.gz
	base64 gateway_arm.gz > gateway_arm.b64
	@echo "=========================================================="
	@echo "SUCCESS: Cross-compiled ARM binary created!"
	@echo "  Binary file     : gateway_arm ($$(ls -lh gateway_arm | awk '{print $$5}'))"
	@echo "  Compressed gz   : gateway_arm.gz ($$(ls -lh gateway_arm.gz | awk '{print $$5}'))"
	@echo "  Base64 for UART : gateway_arm.b64 ($$(ls -lh gateway_arm.b64 | awk '{print $$5}'))"
	@echo "=========================================================="

# Build static ARM binary (runs on ANY Linux kernel without libc dependency)
arm-static:
	$(CC_ARM) $(CFLAGS) -static $(SRCS) -o gateway_arm_static $(LDFLAGS)
	arm-linux-gnueabihf-strip gateway_arm_static
	gzip -c -9 gateway_arm_static > gateway_arm_static.gz
	base64 gateway_arm_static.gz > gateway_arm_static.b64
	@echo "SUCCESS: Static ARM binary created!"

# Compile for local testing on Ubuntu host
native:
	$(CC_HOST) $(CFLAGS) $(SRCS) -o gateway_host $(LDFLAGS)

clean:
	rm -f gateway_arm gateway_arm.gz gateway_arm.b64 gateway_host gateway_arm_static gateway_arm_static.gz gateway_arm_static.b64 gateway_records.dat
