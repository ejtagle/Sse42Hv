p = r'work\Sse42HvDxe\Vmx.c'
d = open(p, 'rb').read()

if b'VMX_MARK' in d:
    raise SystemExit('already instrumented')

# marker helper + macro, right before VmxInitializeForCpu
anchor = b'VmxInitializeForCpu ('
i = d.find(anchor)
if i < 0:
    raise SystemExit('anchor missing')
# walk back to the start of the preceding comment/STATIC block
j = d.rfind(b'STATIC', 0, i)
marker = b'''//
// DIAGNOSTIC: raw progress markers on Bochs's port 0xE9 (its debug console,
// enabled with "port_e9_hack: enabled=1").  The DEBUG() path needs the
// emulated UART to be healthy, which is exactly what is in doubt on the
// CloverEFI/SeaBIOS boot, so init progress is signalled independently.
//
#define VMX_MARK(c)  IoWrite8 (0xE9, (UINT8)(c))

'''
d = d[:j] + marker + d[j:]

# marks around each init step
steps = [
    (b'  Err = AsmVmclear (Ctx->VmcsPhys);', b'  VMX_MARK (\'A\');\n  Err = AsmVmclear (Ctx->VmcsPhys);'),
    (b'  Err = AsmVmptrld (Ctx->VmcsPhys);', b'  VMX_MARK (\'B\');\n  Err = AsmVmptrld (Ctx->VmcsPhys);'),
    (b'  Status = VmxSetupVmcsHost (Ctx);', b'  VMX_MARK (\'C\');\n  Status = VmxSetupVmcsHost (Ctx);'),
    (b'  Status = VmxSetupVmcsGuest (Ctx, 0, 0, 0);', b'  VMX_MARK (\'D\');\n  Status = VmxSetupVmcsGuest (Ctx, 0, 0, 0);'),
    (b'  Status = VmxSetupVmcsControls (Ctx);', b'  VMX_MARK (\'E\');\n  Status = VmxSetupVmcsControls (Ctx);'),
    (b'  VmxHostSyncCpuState (CpuIndex);', b'  VMX_MARK (\'F\');\n  VmxHostSyncCpuState (CpuIndex);'),
    (b'  DEBUG ((DEBUG_INFO, "[Sse42Hv] VMX initialised on cpu%lu\\n", CpuIndex));',
     b'  VMX_MARK (\'G\');\n  DEBUG ((DEBUG_INFO, "[Sse42Hv] VMX initialised on cpu%lu\\n", CpuIndex));'),
]
for old, new in steps:
    if old not in d:
        raise SystemExit('step not found: ' + old.decode()[:40])
    d = d.replace(old, new, 1)

open(p, 'wb').write(d)
print('init markers added')
