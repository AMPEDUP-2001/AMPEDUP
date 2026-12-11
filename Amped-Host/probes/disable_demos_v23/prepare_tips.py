"""Use the original string constructor and retain the disc font and layout metadata."""
from pathlib import Path
import sys

source, output = map(Path, sys.argv[1:])
text = source.read_text()
start = text.index("loc_000B083C: ;")
at = text.index("    PUSH32(esp, 0x000B0862u);", start)
end = text.index("\n", at)
original = text[at:end]
if text.count(original) != 1 or "sub_000A7D10" not in original:
    raise ValueError("Unexpected localized-string constructor")
text = text[:at] + """    {
        extern unsigned amped_keyboard_tip(const char *, const unsigned char *, unsigned, uint16_t *, unsigned);
        uint16_t converted[512];
        /* ebx is the UTF-16 payload. Key, NUL and uint16 length precede it.
         * ecx is the already selected guest destination. Preserve ebx/ebp
         * for the original code which reads the style immediately after it. */
        const char *id = (const char *)&MEM8(ebx - 3 - edx);
        unsigned length = amped_keyboard_tip(id, (const unsigned char *)&MEM8(ebx),
                                             ebp, converted, 512);
        if (length) {
            uint32_t original_args = esp;
            esp -= (length * 2 + 3) & ~3u;
            uint32_t scratch = esp;
            for (unsigned i = 0; i < length; ++i) MEM16(scratch + 2*i) = converted[i];
            PUSH32(esp, length);
            PUSH32(esp, scratch);
            PUSH32(esp, 0x000B0862u); RECOMP_ABI_CALL(0x000A7D10u, sub_000A7D10);
            esp = original_args + 8;
        } else {
""" + original + """
        }
    }""" + text[end:]
output.write_text(text, newline="\n")
