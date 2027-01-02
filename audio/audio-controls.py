"""audio-controls.py CARD.conf HiFi.conf: the mixer settings of the card, the
speakers and microphone 1 as a C++ table."""
import re
import sys

card, profile = (re.sub(r"^\s*#.*$", "", open(name).read(), flags=re.M) for name in sys.argv[1:])
controls = []
for text, start, sequence in ((card, "BootSequence [", "BootSequence"),
                              (profile, "SectionVerb {", "EnableSequence"),
                              (profile, 'SectionDevice."Mic1" {', "EnableSequence")):
    block = re.search(sequence + r" \[(.*?)\]", text[text.index(start):], re.S).group(1)
    found = re.findall(r"cset \"name='([^']+)' ([^\"]+)\"", block)
    assert found and len(found) == block.count("cset")
    controls += found
print("// Generated from the ALSA profile by audio-controls.py.\n#pragma once\n")
print("static constexpr std::pair<const char*, const char*> kBroncoControls[] = {")
for name, value in controls:
    print(f'        {{"{name}", "{value}"}},')
print("};")
