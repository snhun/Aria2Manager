CC      ?= gcc
WINDRES ?= windres
TARGET  := Aria2Manager.exe

CFLAGS  := -std=c11 -finput-charset=UTF-8 -fexec-charset=UTF-8 -DNDEBUG -Os -Wall -Wextra -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 -ffunction-sections -fdata-sections
LDFLAGS := -municode -mwindows -s -Wl,--gc-sections
LIBS    := -luser32 -lgdi32 -lshell32 -ladvapi32 -lole32 -lws2_32

SRCS    := src/main.c src/aria2_proc.c src/log_viewer.c src/tracker_updater.c src/url_parse.c src/url_scheme.c src/tray.c
RES_OBJ := app_res.o

.PHONY: all clean test

all: $(TARGET)

$(RES_OBJ): res/app.rc res/app.manifest res/app.ico res/app_stopped.ico src/resource.h src/version.h
	$(WINDRES) --codepage=65001 res/app.rc -O coff -o $(RES_OBJ)

$(TARGET): $(SRCS) $(RES_OBJ)
	$(CC) $(CFLAGS) $(SRCS) $(RES_OBJ) $(LDFLAGS) $(LIBS) -o $(TARGET)

test:
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror src/url_parse.c tests/test_url_parse.c -o test_url_parse
	./test_url_parse

clean:
	rm -f $(TARGET) $(RES_OBJ) test_url_parse test_url_parse.exe
