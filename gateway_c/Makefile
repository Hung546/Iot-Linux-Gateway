# Makefile for UIT_N06_Gateway
# Project: Do An 1 (CE201 - UIT) - Group N06
# Author : Mai The Hung (24520598)

# Toolchain for cross-compilation (ARM Linux on MYIR i.MX6)
CC_ARM  = arm-linux-gnueabihf-gcc
# Toolchain for local testing on Ubuntu x86
CC_HOST = gcc

CFLAGS  = -O2 -Wall -Wextra -pthread
SRCS    = gateway_server.c cJSON.c
TARGET  = UIT_N06_Gateway

# ---- Default: cross-compile for ARM (dynamic link, chay tren board) ----
arm: $(SRCS)
	$(CC_ARM) $(CFLAGS) -o $(TARGET) $(SRCS) -lpthread
	@echo ""
	@echo "[OK] Built ARM binary: $(TARGET)"
	@echo "     Deploy: scp $(TARGET) root@<board_ip>:/home/root/"
	@file $(TARGET)

# ---- Build for x86 Ubuntu (kiem tra local) ----
host: $(SRCS)
	$(CC_HOST) $(CFLAGS) -o $(TARGET)_host $(SRCS) -lpthread
	@echo "[OK] Built host binary: $(TARGET)_host"

# ---- Static ARM binary (neu can, nhung co the gap van de DNS) ----
arm-static: $(SRCS)
	$(CC_ARM) $(CFLAGS) -static -o $(TARGET)_static $(SRCS) -lpthread
	@echo "[OK] Built static ARM binary: $(TARGET)_static"
	@file $(TARGET)_static

# ---- Nen binary ----
pack: $(TARGET)
	gzip -c $(TARGET) > $(TARGET).gz
	base64 $(TARGET).gz > $(TARGET).b64
	@echo "[OK] Packed: $(TARGET).gz  $(TARGET).b64"

# ---- Deploy len board (thay <BOARD_IP> truoc khi dung) ----
BOARD_IP ?= 10.42.0.209
deploy: $(TARGET)
	scp $(TARGET) root@$(BOARD_IP):/home/root/$(TARGET)
	ssh root@$(BOARD_IP) "chmod +x /home/root/$(TARGET) && echo 'Deploy OK'"
	@echo "[OK] Deployed to board $(BOARD_IP)"

# ---- Khoi dong tren board ----
run-board:
	ssh root@$(BOARD_IP) "pkill $(TARGET) 2>/dev/null; nohup /home/root/$(TARGET) > /tmp/gw.log 2>&1 &"
	@echo "[OK] Started $(TARGET) on board $(BOARD_IP)"
	@echo "     Log: ssh root@$(BOARD_IP) 'tail -f /tmp/gw.log'"

# ---- Xem log tren board ----
log:
	ssh root@$(BOARD_IP) "tail -50 /tmp/gw.log"

# ---- Kiem tra health tren board ----
health:
	curl -s http://$(BOARD_IP):8080/api/v1/health | python3 -m json.tool

# ---- Tat board process ----
stop:
	ssh root@$(BOARD_IP) "pkill $(TARGET) && echo 'Stopped'"

clean:
	rm -f $(TARGET) $(TARGET)_host $(TARGET)_static $(TARGET).gz $(TARGET).b64

.PHONY: arm host arm-static pack deploy run-board log health stop clean
