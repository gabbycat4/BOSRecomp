#!/usr/bin/env python3
"""dis6502.py ROM BANK START END  - disassemble a UxROM bank (bank 7 = $C000 fixed, others $8000)."""
import sys
M={'imm':1,'zp':1,'zpx':1,'zpy':1,'izx':1,'izy':1,'abs':2,'abx':2,'aby':2,'ind':2,'rel':1,'imp':0,'acc':0}
T={}
def a(op,n,m): T[op]=(n,m)
for n,base in [('ORA',0x00),('AND',0x20),('EOR',0x40),('ADC',0x60),('STA',0x80),('LDA',0xA0),('CMP',0xC0),('SBC',0xE0)]:
    for off,m in [(1,'izx'),(5,'zp'),(9,'imm'),(0xD,'abs'),(0x11,'izy'),(0x15,'zpx'),(0x19,'aby'),(0x1D,'abx')]:
        if not (n=='STA' and m=='imm'): a(base+off,n,m)
for n,base in [('ASL',0x00),('ROL',0x20),('LSR',0x40),('ROR',0x60)]:
    a(base+6,n,'zp');a(base+0xA,n,'acc');a(base+0xE,n,'abs');a(base+0x16,n,'zpx');a(base+0x1E,n,'abx')
for op,n,m in [(0x86,'STX','zp'),(0x8E,'STX','abs'),(0x96,'STX','zpy'),(0x84,'STY','zp'),(0x8C,'STY','abs'),(0x94,'STY','zpx'),
 (0xA2,'LDX','imm'),(0xA6,'LDX','zp'),(0xAE,'LDX','abs'),(0xB6,'LDX','zpy'),(0xBE,'LDX','aby'),
 (0xA0,'LDY','imm'),(0xA4,'LDY','zp'),(0xAC,'LDY','abs'),(0xB4,'LDY','zpx'),(0xBC,'LDY','abx'),
 (0xE0,'CPX','imm'),(0xE4,'CPX','zp'),(0xEC,'CPX','abs'),(0xC0,'CPY','imm'),(0xC4,'CPY','zp'),(0xCC,'CPY','abs'),
 (0xC6,'DEC','zp'),(0xCE,'DEC','abs'),(0xD6,'DEC','zpx'),(0xDE,'DEC','abx'),(0xE6,'INC','zp'),(0xEE,'INC','abs'),(0xF6,'INC','zpx'),(0xFE,'INC','abx'),
 (0x24,'BIT','zp'),(0x2C,'BIT','abs'),(0x4C,'JMP','abs'),(0x6C,'JMP','ind'),(0x20,'JSR','abs'),(0x60,'RTS','imp'),(0x40,'RTI','imp'),
 (0x10,'BPL','rel'),(0x30,'BMI','rel'),(0x50,'BVC','rel'),(0x70,'BVS','rel'),(0x90,'BCC','rel'),(0xB0,'BCS','rel'),(0xD0,'BNE','rel'),(0xF0,'BEQ','rel'),
 (0x18,'CLC','imp'),(0x38,'SEC','imp'),(0x58,'CLI','imp'),(0x78,'SEI','imp'),(0xB8,'CLV','imp'),(0xD8,'CLD','imp'),(0xF8,'SED','imp'),
 (0xAA,'TAX','imp'),(0x8A,'TXA','imp'),(0xA8,'TAY','imp'),(0x98,'TYA','imp'),(0xBA,'TSX','imp'),(0x9A,'TXS','imp'),
 (0x48,'PHA','imp'),(0x68,'PLA','imp'),(0x08,'PHP','imp'),(0x28,'PLP','imp'),(0xCA,'DEX','imp'),(0x88,'DEY','imp'),(0xE8,'INX','imp'),(0xC8,'INY','imp'),(0xEA,'NOP','imp')]:
    a(op,n,m)
def dis(rom,bank,start,end):
    org=0xC000 if bank==7 else 0x8000
    d=rom[16+bank*0x4000:16+(bank+1)*0x4000]; pc=start; out=[]
    while pc<end:
        op=d[pc-org]
        if op not in T: out.append('%04X  .db $%02X'%(pc,op)); pc+=1; continue
        n,m=T[op]; k=M[m]; b=d[pc-org+1:pc-org+1+k]; v=b[0]|(b[1]<<8 if k==2 else 0) if k else 0
        s={'imm':'#$%02X','zp':'$%02X','zpx':'$%02X,X','zpy':'$%02X,Y','izx':'($%02X,X)','izy':'($%02X),Y','abs':'$%04X','abx':'$%04X,X','aby':'$%04X,Y','ind':'($%04X)','imp':'','acc':'A'}.get(m)
        arg = ('$%04X'%(pc+2+(v-256 if v>127 else v))) if m=='rel' else (s%v if '%' in (s or '') else s)
        out.append('%04X  %-3s %s'%(pc,n,arg)); pc+=1+k
    return out
if __name__=='__main__':
    rom=open(sys.argv[1],'rb').read()
    print('\n'.join(dis(rom,int(sys.argv[2]),int(sys.argv[3],16),int(sys.argv[4],16))))
