import re
import sys
repo=sys.argv[1] if len(sys.argv)>1 else 'droidshock3'
base=repo+'/ffsds3/lib/src/'
# --- HID report descriptor ---
dev=open(base+'device.dart').read()
m=re.search(r'reportDescriptor:\s*const\s*\[(.*?)\],\s*config',dev,re.S)
rd=[int(x,16) for x in re.findall(r'0x[0-9A-Fa-f]{2}',re.sub(r'//[^\n]*','',m.group(1)))]
# --- EEPROM ---
src=re.sub(r'//[^\n]*','',open(base+'board/eeprom.dart').read())
i=src.index('Eeprom({int firmware'); j=src.index('bankB = Uint8List(256)')
k=src.index('/// EEPROM bank 0',j) if '/// EEPROM bank 0' in src[j:] else len(src)
parts={'A':src[i:j],'B':src[j:src.index('final Uint8List bankA')]}
fw=0x0C08; ct=0x04
def ev(tok):
    tok=tok.strip()
    return {'firmware.byte(0)':fw&0xFF,'firmware.byte(1)':(fw>>8)&0xFF,'controllerType':ct}.get(tok, None) if not tok.startswith('0x') else int(tok,16)
banks={}
for name,txt in parts.items():
    b=bytearray(256)
    for mm in re.finditer(r'setAll\(\s*(0x[0-9A-Fa-f]+),\s*(?:const\s*)?\[(.*?)\]\s*\)',txt,re.S):
        addr=int(mm.group(1),16)
        vals=[ev(t) for t in mm.group(2).split(',') if t.strip()]
        assert None not in vals,(name,hex(addr),mm.group(2)[:60])
        b[addr:addr+len(vals)]=bytes(vals)
    banks[name]=bytes(b)
def arr(n,b,per=16):
    s='static const uint8_t %s[%d] = {\n'%(n,len(b))
    for o in range(0,len(b),per):
        s+='    '+', '.join('0x%02X'%x for x in b[o:o+per])+',\n'
    return s+'};\n'
out='/* Generated from GuillaumeMCK/droidshock3 (MIT) ffsds3 sources by gen.py. */\n#pragma once\n#include <stdint.h>\n'
out+=arr('DS3_REPORT_DESC',bytes(rd))+'#define DS3_REPORT_DESC_LEN %d\n'%len(rd)
out+=arr('DS3_EEPROM_A_INIT',banks['A'])+arr('DS3_EEPROM_B_INIT',banks['B'])
open(sys.argv[2] if len(sys.argv)>2 else 'source/ds3_tables.h','w').write(out)
print('report desc len',len(rd),'bankA nonzero',sum(1 for x in banks['A'] if x),'bankB nonzero',sum(1 for x in banks['B'] if x))
print('A[0:4]',banks['A'][:4].hex(),'A[0x60]',hex(banks['A'][0x60]),'B[0x90:0x98]',banks['B'][0x90:0x98].hex())
