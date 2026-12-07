# ----------------------------
# Makefile Options
# ----------------------------

NAME = LOCK
ICON = icon.png
DESCRIPTION = "Color Lock Screen"
COMPRESSED = NO
ARCHIVED = YES

CFLAGS = -Wall -Wextra -Oz
CXXFLAGS = -Wall -Wextra -Oz

# ----------------------------

include $(shell cedev-config --makefile)
