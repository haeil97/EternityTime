# EternityTime

TCP 연결을 강제 종료시켜 재접속을 유도하는 전장 재접기
단축키: F8

## 빌드

Windows x64용 MinGW-w64 환경

```sh
windres EternityTime.rc -O coff -o EternityTime.res
g++ -std=c++20 -O2 -DUNICODE -D_UNICODE -municode -mwindows -static EternityTime.cpp EternityTime.res -liphlpapi -lws2_32 -lshell32 -o EternityTime.exe
```
