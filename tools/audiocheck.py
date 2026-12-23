"""Vergleicht die Tonausgabe des Players (SDL-Disk-Treiber, s16 stereo) mit einer Referenz.

Aufruf: audiocheck.py ausgabe.raw referenz.raw rate [toleranz]
Sucht die Stelle der Ausgabe in der Referenz (Kreuzkorrelation) und meldet die größte Abweichung.
"""
import sys
import numpy as np

out = np.fromfile(sys.argv[1], dtype="<i2").reshape(-1, 2).astype(np.int32)
ref = np.fromfile(sys.argv[2], dtype="<i2").reshape(-1, 2).astype(np.int32)
rate = int(sys.argv[3])
tol = int(sys.argv[4]) if len(sys.argv) > 4 and sys.argv[4].isdigit() else 0

nz = np.nonzero(np.any(out != 0, axis=1))[0]
if len(nz) == 0:
    print("FEHLER: Ausgabe ist komplett still")
    sys.exit(1)
start = nz[0] + rate // 4 if "--tail" not in sys.argv else len(out) - rate - rate // 10  # Anfang bzw. letzte Sekunde
seg = out[start:start + rate]       # eine Sekunde
if len(seg) < rate:
    print("FEHLER: zu wenig Ausgabe", len(out))
    sys.exit(1)

a = ref[:, 0].astype(np.float64)
b = seg[:, 0].astype(np.float64)
n = 1
while n < len(a) + len(b):
    n *= 2
corr = np.fft.irfft(np.fft.rfft(a, n) * np.conj(np.fft.rfft(b, n)), n)
off = int(np.argmax(corr[: len(a) - len(b) + 1]))
diff = np.abs(ref[off:off + len(seg)] - seg)
mx = int(diff.max())
# danach möglichst viel weiter vergleichen (bis zum Ende der Ausgabe oder Referenz)
end = min(len(out) - start, len(ref) - off)
full = np.abs(ref[off:off + end] - out[start:start + end])
first_bad = np.nonzero(full.max(axis=1) > tol)[0]
ok_len = (first_bad[0] if len(first_bad) else end) / rate
print(f"Fundstelle in Referenz: {off / rate:.3f} s, max. Abweichung (1 s): {mx}, "
      f"übereinstimmend über {ok_len:.2f} s von {end / rate:.2f} s, L==R: {bool(np.all(seg[:,0]==seg[:,1]))}")
sys.exit(0 if mx <= tol else 1)
