# mkelf.py
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
import struct,sys
o=open(sys.argv[1],'rb').read()
shoff,=struct.unpack_from('<I',o,0x20); shentsize,shnum,shstrndx=struct.unpack_from('<HHH',o,0x2e)
secs=[struct.unpack_from('<IIIIIIIIII',o,shoff+i*shentsize) for i in range(shnum)]
strtab=secs[shstrndx]; name=lambda n:o[strtab[4]+n:o.index(b'\0',strtab[4]+n)].decode()
text=[s for s in secs if name(s[0])=='.text'][0]; code=o[text[4]:text[4]+text[5]]
base=0x10000; hdr=52+32; entry=base+hdr
eh=struct.pack('<4sBBBB8sHHIIIIIHHHHHH',b'\x7fELF',1,1,1,0,b'\0'*8,2,40,1,entry,52,0,0x5000400,52,32,1,0,0,0)
ph=struct.pack('<IIIIIIII',1,0,base,base,hdr+len(code),hdr+len(code)+4096,7,0x1000)
open(sys.argv[2],'wb').write(eh+ph+code)
