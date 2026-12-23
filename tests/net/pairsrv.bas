REM Network speed between two RISC OS machines: the listening end. Port 5201.
REM Receives N% bytes from the other end, then sends N% back, timing each.
ON ERROR PRINT "NET ERROR ";REPORT$;" (";ERR;") at line ";ERL:END
N%=1024*1024*1024
DIM sa% 16, l% 4, buf% 65540
FOR i%=0 TO 15:sa%?i%=0:NEXT
sa%?0=2:sa%?2=&14:sa%?3=&51
SYS "Socket_Creat",2,1,0 TO s%
!l%=1:SYS "Socket_Setsockopt",s%,&FFFF,4,l%,4
SYS "Socket_Bind",s%,sa%,16
SYS "Socket_Listen",s%,1
PRINT "NET LISTEN"
!l%=16:SYS "Socket_Accept",s%,sa%,l% TO c%
PRINT "NET ACCEPTED ";sa%?4;".";sa%?5;".";sa%?6;".";sa%?7
n%=0:t%=TIME
REPEAT
  SYS "Socket_Read",c%,buf%,65536 TO k%
  IF k%>0 THEN n%+=k%
UNTIL k%<=0 OR n%>=N%
t%=TIME-t%:IF t%<1 THEN t%=1
PRINT "NET RECV ";n%;" bytes in ";t%;" cs = ";INT(n%/t%*8/1E5)/100;" Gbps"
m%=0:t%=TIME
REPEAT
  w%=N%-m%:IF w%>65536 THEN w%=65536
  SYS "Socket_Write",c%,buf%,w% TO k%
  IF k%>0 THEN m%+=k%
UNTIL k%<=0 OR m%>=N%
t%=TIME-t%:IF t%<1 THEN t%=1
PRINT "NET SENT ";m%;" bytes in ";t%;" cs"
SYS "Socket_Close",c%:SYS "Socket_Close",s%
PRINT "NET DONE"
