import sys
sys.path.insert(0, '.')
from lib.device import Device
d = Device('dream2lte')
text = d.fstab()
open('/tmp/fstab.samsungexynos8895', 'w', newline='\n').write(text)
print(text)
