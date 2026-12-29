#CROSS_COMPILE := aarch64-none-linux-gnu-
CC := gcc
SRC := aesdsocket.c
TARGET = aesdsocket

all: $(TARGET)

$(TARGET) :
	$(CROSS_COMPILE)$(CC) $(SRC) -o $(TARGET) -Wall -Werror

clean:
	-rm -f *.o $(TARGET)
