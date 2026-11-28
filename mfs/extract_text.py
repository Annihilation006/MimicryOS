"""从 PE 中按结构提取 .text 段为平坦二进制（替代 llvm-objcopy 在无调试目录时的报错）。

用法: python mfs/extract_text.py mfs/mfs.exe mfs/mfs.bin
"""
import struct
import sys

src, dst = sys.argv[1], sys.argv[2]
data = open(src, 'rb').read()

if data[:2] != b'MZ':
    raise SystemExit('not a PE: missing MZ')
e_lfanew = struct.unpack_from('<I', data, 0x3C)[0]
if data[e_lfanew:e_lfanew + 4] != b'PE\0\0':
    raise SystemExit('not a PE: missing PE signature')

nsec = struct.unpack_from('<H', data, e_lfanew + 6)[0]
opt_size = struct.unpack_from('<H', data, e_lfanew + 20)[0]
sec_table = e_lfanew + 24 + opt_size

for i in range(nsec):
    off = sec_table + i * 40
    name = data[off:off + 8].rstrip(b'\0')
    vsize, vaddr, rsize, roff = struct.unpack_from('<IIII', data, off + 8)
    if name == b'.text':
        body = data[roff:roff + rsize]
        open(dst, 'wb').write(body)
        print('extracted .text: rva=0x%x filesz=%d' % (vaddr, rsize))
        break
else:
    raise SystemExit('no .text section found')
