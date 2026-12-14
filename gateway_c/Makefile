# Makefile for UIT_N06_Gateway
# Project: Do An 1 (CE201 - UIT) - Group N06
# Author : Mai The Hung (24520598)

CC_ARM  = arm-linux-gnueabihf-gcc
CC_HOST = gcc

CFLAGS  = -O2 -Wall -Wextra -pthread
SRCS    = gateway_server.c cJSON.c
TARGET  = UIT_N06_Gateway

BOARD_IP ?= mys6ul14x14.local
SCP_CMD  = scp -O

# ---- Default: static cross-compiled ARM binary (required for MYIR glibc) ----
arm: $(SRCS)
	$(CC_ARM) $(CFLAGS) -static -o $(TARGET) $(SRCS) -lpthread
	@echo ""
	@echo "[OK] Built static ARM binary: $(TARGET)"
	@file $(TARGET)

# ---- Dynamic ARM binary (only if board glibc matches host) ----
arm-dynamic: $(SRCS)
	$(CC_ARM) $(CFLAGS) -o $(TARGET)_dyn $(SRCS) -lpthread
	@echo "[OK] Built dynamic ARM binary: $(TARGET)_dyn"
	@file $(TARGET)_dyn

# ---- Build for x86 Ubuntu (local testing) ----
host: $(SRCS)
	$(CC_HOST) $(CFLAGS) -o $(TARGET)_host $(SRCS) -lpthread
	@echo "[OK] Built host binary: $(TARGET)_host"

# ---- Deploy binary, config, and init script to board ----
deploy: $(TARGET)
	-ssh root@$(BOARD_IP) "/etc/init.d/uit_n06_gateway stop 2>/dev/null || true"
	$(SCP_CMD) $(TARGET) gateway_config.json gateway_service.sh root@$(BOARD_IP):/home/root/
	ssh root@$(BOARD_IP) "chmod +x /home/root/$(TARGET) /home/root/gateway_service.sh && echo 'Deploy OK'"
	@echo "[OK] Deployed to board $(BOARD_IP)"

# ---- Start gateway on board via watchdog script ----
run-board:
	ssh root@$(BOARD_IP) "/home/root/gateway_service.sh restart"
	@echo "[OK] Started $(TARGET) on board $(BOARD_IP)"

# ---- View board log ----
log:
	ssh root@$(BOARD_IP) "tail -50 /tmp/gw.log"

# ---- Check board health ----
health:
	curl -s http://$(BOARD_IP):8080/api/v1/health

# ---- Stop board service ----
stop:
	ssh root@$(BOARD_IP) "/home/root/gateway_service.sh stop"

clean:
	rm -f $(TARGET) $(TARGET)_host $(TARGET)_dyn

.PHONY: arm arm-dynamic host deploy run-board log health stop clean
