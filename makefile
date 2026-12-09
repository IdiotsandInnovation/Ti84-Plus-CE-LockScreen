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

# ----------------------------
# Lock-Lite: blocky font only, no Font setting (bin/LOCKLITE.8xp)
# ----------------------------
lite:
	$(MAKE) NAME=LOCKLITE DESCRIPTION='"Color Lock Screen Lite"' \
		CFLAGS="$(CFLAGS) -DLOCK_LITE=1" OBJDIR=obj/lite BINDIR=bin

.PHONY: lite
