REM DiscSpeed: how fast a RISC OS machine reads and writes a disc.
REM Runs anywhere RISC OS does (RoMac, RoWin, a Raspberry Pi) on any folder.
REM   *Set DiscSpeed$Dir <folder>     where to test (asked for if not set)
REM   *Set DiscSpeed$Files <n>        files to write (default 10)
REM   *Set DiscSpeed$MB <n>           MB in each file (default 3968, under 4 GB)
REM The defaults write about 39 GB, more than a 36 GB Mac keeps in its cache,
REM so the reads come from the drive. On a Pi, 1 file of 1024 MB is plenty.
REM Tests, in this order:
REM   write   the files, 1 MB at a time; then *macOS sync where there is one,
REM           so the Mac's cache is on the drive before the clock stops
REM   random  20000 reads of 4 KB at random places in file 2 (or 1)
REM   read    file 1, 1 MB at a time
REM   small   1000 files of 4 KB saved, then deleted
REM Everything it wrote is deleted at the end.
ON ERROR PRINT "DISC ERROR ";REPORT$;" (";ERR;") at line ";ERL:END
d$=FNvar("DiscSpeed$Dir"):IF d$="" INPUT "Folder to test in: " d$
n%=VAL FNvar("DiscSpeed$Files"):IF n%<1 n%=10
mb%=VAL FNvar("DiscSpeed$MB"):IF mb%<1 OR mb%>4095 mb%=3968
bs%=1<<20:DIM b% bs%-1
s%=&2545F491
FOR i%=0 TO bs%-4 STEP 4:PROCnext:b%!i%=s%:NEXT
t$=d$+".DiscSpeed"
SYS "OS_File",8,t$
PRINT "DISC folder ";d$;", ";n%;" files of ";mb%;" MB"

REM write
t%=TIME
FOR f%=1 TO n%
  h%=OPENOUT(t$+".F"+STR$f%)
  FOR k%=1 TO mb%:SYS "OS_GBPB",2,h%,b%,bs%:NEXT
  CLOSE#h%
NEXT
SYS "XOS_CLI","macOS sync"
w%=TIME-t%:IF w%<1 w%=1
PRINT "DISC write ";FNmb(n%*mb%,w%);" MB/s (";n%*mb%;" MB in ";FNd1(w% DIV 10);" s)"

REM random 4 KB reads
f%=2:IF n%<2 f%=1
blocks%=mb%*256:N%=20000
h%=OPENIN(t$+".F"+STR$f%)
t%=TIME
FOR k%=1 TO N%
  PROCnext:o%=((s% AND &7FFFFFFF) MOD blocks%)<<12
  SYS "OS_GBPB",3,h%,b%,4096,o%
NEXT
r%=TIME-t%:IF r%<1 r%=1
CLOSE#h%
PRINT "DISC random 4K ";INT(N%*100/r%);" reads/s, ";INT(r%*10000/N%);" us each, ";FNd1(N%*4000 DIV 1024 DIV r%);" MB/s"

REM sequential read
h%=OPENIN(t$+".F1")
t%=TIME
FOR k%=1 TO mb%:SYS "OS_GBPB",4,h%,b%,bs%:NEXT
r%=TIME-t%:IF r%<1 r%=1
CLOSE#h%
PRINT "DISC read ";FNmb(mb%,r%);" MB/s (";mb%;" MB in ";FNd1(r% DIV 10);" s)"

REM small files
SYS "OS_File",8,t$+".Small"
t%=TIME
FOR k%=1 TO 1000:SYS "OS_File",10,t$+".Small.S"+STR$k%,&FFD,,b%,b%+4096:NEXT
c%=TIME-t%:IF c%<1 c%=1
t%=TIME
FOR k%=1 TO 1000:SYS "OS_File",6,t$+".Small.S"+STR$k%:NEXT
e%=TIME-t%:IF e%<1 e%=1
PRINT "DISC small files ";INT(100000/c%);" saved/s, ";INT(100000/e%);" deleted/s"

OSCLI "Wipe "+t$+" ~CFR~V"
PRINT "DISC done"
END

REM xorshift: a new pseudo-random s% (no multiplies, so no overflow)
DEF PROCnext
s%=s% EOR (s%<<13):s%=s% EOR (s%>>>17):s%=s% EOR (s%<<5)
ENDPROC

REM MB/s to one decimal place from MB and centiseconds
DEF FNmb(m%,cs%)=FNd1(m%*1000 DIV cs%)

REM tenths as "123.4"
DEF FNd1(x%)=STR$(x% DIV 10)+"."+STR$(x% MOD 10)

DEF FNvar(v$)
LOCAL l%,r%,f%
DIM l% 256
SYS "XOS_ReadVarVal",v$,l%,255,0,3 TO ,,r%;f%
IF f% AND 1 THEN r%=0
l%?r%=13
=$l%
