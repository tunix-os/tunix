.PHONY: all left right children
all: left right
left right:
	+$(MAKE) -f /tmp/jobserver.mk prefix=$@ children
children: $(prefix)-a $(prefix)-b
$(prefix)-a $(prefix)-b:
	@case "$(MAKEFLAGS)" in *--jobserver-auth=fifo:*) ;; *) exit 1 ;; esac
	@echo done >$@
