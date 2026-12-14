#!/bin/sh
# Run in ~/wlshim on the build VM: blob/wl_orig.o (wl.o_saved-63178-arm) -> blob/wl_prep.o using the
# lists that tools/prep_blob.py wrote into gen/.
set -e
X=${CROSS_COMPILE:-arm-linux-gnueabihf-}
R=""
for s in $(cat gen/remove_sections.txt); do R="$R -R $s -R .rel$s"; done
${X}objcopy $R --weaken-symbols=gen/weaken.txt blob/wl_orig.o blob/wl_p1.o
${X}objcopy --redefine-syms=gen/redef.txt blob/wl_p1.o blob/wl_prep.o
rm -f blob/wl_p1.o
echo "wl_prep.o: $(${X}nm blob/wl_prep.o | grep -c ' U ') undefined"

# Optional call tracing (gen/trace.txt: one blob function per line). Every branch to F goes to
# __wltr_F (ARM veneer) -> wlshim_tr_F (C, logs) -> __wltt_F (Thumb->ARM entry) -> F.
: > gen/wl_trace.S; : > gen/wl_trace.h
FUNCS=$(grep -v '^#' gen/trace.txt 2>/dev/null | awk '{print $1}')
if [ -n "$FUNCS" ]; then
	{ echo '	.section .note.GNU-stack,"",%progbits'; echo '	.section .rodata.wltrace_refs,"a"'; for f in $FUNCS; do echo "	.word __wltr_$f"; done; } > blob/trace_refs.S
	${X}as -o blob/trace_refs.o blob/trace_refs.S
	${X}ld -r -o blob/wl_t.o blob/wl_prep.o blob/trace_refs.o
	python3 tools/retarget_calls.py blob/wl_t.o gen/trace.txt
	mv blob/wl_t.o blob/wl_prep.o
	rm -f blob/trace_refs.S blob/trace_refs.o
	{ echo '	.syntax unified'; echo '	.section .text.wl_trace,"ax",%progbits'
	  for f in $FUNCS; do
		printf '\t.arm\n\t.align 2\n\t.global __wltr_%s\n\t.type __wltr_%s, %%function\n__wltr_%s:\n\tldr\tip, =wlshim_tr_%s\n\tbx\tip\n\t.ltorg\n' $f $f $f $f
		printf '\t.thumb\n\t.align 2\n\t.global __wltt_%s\n\t.type __wltt_%s, %%function\n\t.thumb_func\n__wltt_%s:\n\tldr\tip, =%s\n\tbx\tip\n\t.ltorg\n' $f $f $f $f
	  done; } > gen/wl_trace.S
	for f in $FUNCS; do echo "WLTR($f)"; done > gen/wl_trace.h
fi
