REM Runway's network test: TCP to 1.1.1.1 port 80, an HTTP request, the reply's first line
ON ERROR PRINT "NET ERROR ";REPORT$;" (";ERR;") at line ";ERL:END
DIM sa% 16, buf% 4100
FOR i%=0 TO 15:sa%?i%=0:NEXT
sa%?0=2:sa%?2=0:sa%?3=80:sa%?4=1:sa%?5=1:sa%?6=1:sa%?7=1
SYS "Socket_Creat",2,1,0 TO s%
PRINT "NET SOCKET ";s%
SYS "Socket_Connect",s%,sa%,16
PRINT "NET CONNECTED"
r$="GET / HTTP/1.0"+CHR$13+CHR$10+"Host: one.one.one.one"+CHR$13+CHR$10+"Connection: close"+CHR$13+CHR$10+CHR$13+CHR$10
$buf%=r$
SYS "Socket_Write",s%,buf%,LEN r$ TO w%
PRINT "NET SENT ";w%
n%=0
REPEAT
  SYS "Socket_Read",s%,buf%+n%,4000-n% TO k%
  IF k%>0 THEN n%+=k%
UNTIL k%<=0 OR n%>=4000
SYS "Socket_Close",s%
PRINT "NET GOT ";n%;" bytes"
buf%?n%=13
IF LEFT$($buf%,5)="HTTP/" THEN PRINT "NET OK ";$buf% ELSE PRINT "NET BAD REPLY"
