CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -I include
LIBS    = -lext2fs -lcom_err -lntfs-3g -lpthread

SRCDIR   = src
INCDIR   = include
BUILDDIR = build
TARGET   = $(BUILDDIR)/dfind

SRCS = $(SRCDIR)/main.c \
       $(SRCDIR)/util.c \
       $(SRCDIR)/live.c \
       $(SRCDIR)/fs_ext.c \
       $(SRCDIR)/fs_ntfs.c

HEADERS = $(INCDIR)/dfind.h

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HEADERS) | $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LIBS)

$(BUILDDIR):
	mkdir -p $(BUILDDIR)

clean:
	rm -rf $(BUILDDIR)
