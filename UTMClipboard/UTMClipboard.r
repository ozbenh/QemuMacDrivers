#include "Retro68.r"

type 'INIT' {
	RETRO68_CODE_TYPE
};

/* Loaded into the system heap, locked; _start detaches it to stay resident */
resource 'INIT' (128, sysheap, locked) {
	dontBreakAtEntry, $$read("UTMClipboard.flt");
};
