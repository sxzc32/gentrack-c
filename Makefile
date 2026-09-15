CC = gcc
CFLAGS = -Wall -Wextra -O2 -g -D_DEFAULT_SOURCE

# 第三方库路径
MHD_PREFIX   = /home/app/packet/source/gitee/mhd_prefix
PG_PREFIX    = /usr/local/postgresql
MOSQ_PREFIX  = /usr/local/mosquitto
HIREDIS_DIR  = /home/app/packet/source/gitee/zcgeos

INCLUDES = -I$(MHD_PREFIX)/include -I/usr/include/cjson -I./include
INCLUDES += -I$(PG_PREFIX)/include
# libwebsockets: 系统未装，从 Debian deb 解包到用户级 prefix（含 rpath 运行期查找）
LWS_PREFIX   = /home/app/.local/lws
INCLUDES += -I$(LWS_PREFIX)/usr/include
# mosquitto 客户端头文件优先取源码树（/usr/local 装的是 broker 头，
# 缺 mosquitto/ 子目录布局，<mosquitto/mqtt_protocol.h> 等无法解析）
MOSQ_SRC     = /home/app/packet/source/gitee/mosquitto
INCLUDES += -I$(MOSQ_SRC)/include
INCLUDES += -I$(MOSQ_PREFIX)/include
INCLUDES += -I$(HIREDIS_DIR)/inc
INCLUDES += -I/usr/include

LDFLAGS = -L$(MHD_PREFIX)/lib -L/usr/local/lib -L/usr/lib/x86_64-linux-gnu
LDFLAGS += -L/usr/lib/x86_64-linux-gnu/cjson
LDFLAGS += -L$(PG_PREFIX)/lib
LDFLAGS += -L$(MOSQ_PREFIX)/lib
LDFLAGS += -L$(LWS_PREFIX)/usr/lib/x86_64-linux-gnu
LDFLAGS += -Wl,-rpath,$(LWS_PREFIX)/usr/lib/x86_64-linux-gnu
LDFLAGS += -L$(HIREDIS_DIR)/lib
LDFLAGS += -L/usr/lib64

LIBS = -lmicrohttpd -lpq -lhiredis -lmosquitto -lssl -lcrypto -lcjson -lwebsockets -lm -lpthread

SRC_DIR = src
OBJ_DIR = obj
TARGET  = gentrack_server

SRCS = $(wildcard $(SRC_DIR)/*.c)
OBJS = $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/%.o, $(SRCS))

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

clean:
	rm -rf $(OBJ_DIR) $(TARGET)

run: $(TARGET)
	./$(TARGET)

.PHONY: all clean run
