"""Tira o atributo MethodParameters dos .class.

O javac do JDK 21 grava parâmetros sem nome (mandated) nas classes internas e o D8 8.2.2 quebra com isso.
O atributo só serve para reflexão; o app não usa.
"""
import os
import struct
import sys


def strip(data):
    p = 10
    count = struct.unpack('>H', data[8:10])[0]
    utf8 = {}
    i = 1
    while i < count:
        tag = data[p]
        if tag == 1:
            n = struct.unpack('>H', data[p + 1:p + 3])[0]
            utf8[i] = data[p + 3:p + 3 + n]
            p += 3 + n
        elif tag in (3, 4, 9, 10, 11, 12, 17, 18):
            p += 5
        elif tag in (5, 6):
            p += 9
            i += 1
        elif tag in (7, 8, 16, 19, 20):
            p += 3
        elif tag == 15:
            p += 4
        else:
            raise ValueError('tag %d' % tag)
        i += 1
    out = bytearray(data[:p])
    out += data[p:p + 6]  # access, this, super
    p += 6
    ni = struct.unpack('>H', data[p:p + 2])[0]
    out += data[p:p + 2 + 2 * ni]
    p += 2 + 2 * ni

    def members(p, out):
        n = struct.unpack('>H', data[p:p + 2])[0]
        out += data[p:p + 2]
        p += 2
        for _ in range(n):
            out += data[p:p + 6]
            p += 6
            p = attrs(p, out)
        return p

    def attrs(p, out):
        n = struct.unpack('>H', data[p:p + 2])[0]
        p += 2
        kept = []
        for _ in range(n):
            name = struct.unpack('>H', data[p:p + 2])[0]
            ln = struct.unpack('>I', data[p + 2:p + 6])[0]
            blob = data[p:p + 6 + ln]
            p += 6 + ln
            if utf8.get(name) != b'MethodParameters':
                kept.append(blob)
        out += struct.pack('>H', len(kept))
        for b in kept:
            out += b
        return p

    p = members(p, out)  # campos
    p = members(p, out)  # métodos
    attrs(p, out)        # atributos da classe
    return bytes(out)


for root, _, files in os.walk(sys.argv[1]):
    for f in files:
        if f.endswith('.class'):
            path = os.path.join(root, f)
            with open(path, 'rb') as fh:
                d = fh.read()
            nd = strip(d)
            if nd != d:
                with open(path, 'wb') as fh:
                    fh.write(nd)
