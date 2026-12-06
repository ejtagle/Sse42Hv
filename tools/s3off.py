import io

# 1) production DSC: S3 self-test trigger OFF (S3 itself stays armed)
p = r'work\Sse42HvDxe\Sse42HvDxe.dsc'
d = open(p, 'r', newline='').read()
assert 'gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|TRUE' in d
d = d.replace('gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|TRUE',
              'gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|FALSE')
open(p, 'w', newline='').write(d)

# 2) stale message text: the delay is 40 ms, not 2 s
p = r'work\Sse42HvDxe\DxeMain.c'
d = open(p, 'r', newline='').read()
old = 'S3 test: trigger deferred 2 s so AcpiS3ContextSave can '
new = 'S3 test: trigger deferred 40 ms so AcpiS3ContextSave can '
assert old in d, 'message not found'
open(p, 'w', newline='').write(d.replace(old, new))
print('dsc + message updated')
