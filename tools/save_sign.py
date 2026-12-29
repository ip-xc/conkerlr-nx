"""Signs a conker.bin for this port: the runtime's XboxSignatureKey is 16 zero bytes, a console's save has its own key.
usage: python -I save_sign.py <conker.bin> <out>   (the source stays as it is)"""
import hashlib, hmac, sys

KEY, SIZE, HEAD, TAIL = bytes(16), 0x1600, 0xC, 0x1600 - 20


def sign(d):
    d = bytearray(d)
    if len(d) != SIZE: raise ValueError(f'{len(d)} bytes, expected {SIZE}')
    d[HEAD:HEAD + 20] = hmac.new(KEY, bytes(d[:HEAD]), hashlib.sha1).digest()
    d[TAIL:] = hmac.new(KEY, bytes(d[:TAIL]), hashlib.sha1).digest()
    return bytes(d)


if __name__ == '__main__':
    out = sign(open(sys.argv[1], 'rb').read())
    open(sys.argv[2], 'wb').write(out)
    print('signed', sys.argv[2])
