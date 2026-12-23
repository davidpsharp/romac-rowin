REM Network speed between two machines: the connecting end. Port 5201 on
REM the address in system variable NetPeer$ (a.b.c.d). Sends N% bytes, then
REM receives N% back, timing each.
ON ERROR PRINT "NET ERROR ";REPORT$;" (";ERR;") at line ";ERL:END
N%=1024*1024*1024
DIM sa% 16, buf% 65540, v% 64
FOR i%=0 TO 15:sa%?i%=0:NEXT
SYS "OS_ReadVarVal","NetPeer$",v%,63,0,0 TO ,,l%:v%?l%=13:p$=$v%
sa%?0=2:sa%?2=&14:sa%?3=&51
FOR i%=4 TO 7:d%=INSTR(p$+".","."):sa%?i%=VAL LEFT$(p$,d%-1):p$=MID$(p$,d%+1):NEXT
SYS "Socket_Creat",2,1,0 TO s%
SYS "Socket_Connect",s%,sa%,16
PRINT "NET CONNECTED"
m%=0:t%=TIME
REPEAT
  w%=N%-m%:IF w%>65536 THEN w%=65536
  SYS "Socket_Write",s%,buf%,w% TO k%
  IF k%>0 THEN m%+=k%
UNTIL k%<=0 OR m%>=N%
t%=TIME-t%:IF t%<1 THEN t%=1
PRINT "NET SENT ";m%;" bytes in ";t%;" cs"
n%=0:t%=TIME
REPEAT
  SYS "Socket_Read",s%,buf%,65536 TO k%
  IF k%>0 THEN n%+=k%
UNTIL k%<=0 OR n%>=N%
t%=TIME-t%:IF t%<1 THEN t%=1
PRINT "NET RECV ";n%;" bytes in ";t%;" cs = ";INT(n%/t%*8/1E5)/100;" Gbps"
SYS "Socket_Close",s%
PRINT "NET DONE"
