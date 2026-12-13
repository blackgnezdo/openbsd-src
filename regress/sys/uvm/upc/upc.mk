# Every UPC kernel starts this task queue in uvn_init().
_UPC_ACTIVE!=	ps -axk -o ppid= -o ucomm= | \
		awk '$$1 == 0 && $$2 == "upcclean" { found=1 } END { print found ? "yes" : "no" }'
.if ${_UPC_ACTIVE} == "no"
REGRESS_SKIP_TARGETS+=	${UPC_KERNEL_TARGETS}
.endif
