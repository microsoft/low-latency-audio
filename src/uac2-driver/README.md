USB Audio Class 2 Driver

## Testing USB completion order and missed packets

From a Visual Studio developer command prompt in this directory, run the following without installing the driver or connecting a device:

```cmd
cl /nologo /W4 /WX /EHsc tests\IsoCompletionQueueTests.cpp && IsoCompletionQueueTests.exe
```

The test checks that a late transfer doesn't change the order of the next USB requests or move their timestamps backward. It also covers completions during startup and inside a send, plus recovery when the mixer misses part of a packet or several trips around the USB ring.

The driver reports an ASIO overload when audio packets fail, need replacement, or pass their deadline in the ring. A long completion interval or low output lead alone is a timing warning, not proof that audio was lost. Hosts must opt in with `future(kAsioCanReportOverload, nullptr)` to receive `kAsioOverload`.
