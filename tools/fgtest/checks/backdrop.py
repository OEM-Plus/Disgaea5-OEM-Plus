# fgtest's backdrop: four turning squares (red, green, blue, yellow; 48 to 18 pixels) around (604, 266). Each turns
# under 4 degrees a tick, so a pixel of the in-between frame in a copy's colour must have that colour in one of the two
# game frames, and a pixel that has it in both must have it in between. A copy drawn halfway to another copy is a
# square of another size and turn: hundreds of pixels break that.
import glob, os, sys, numpy as np
from PIL import Image
d = sys.argv[1]
st = sorted(glob.glob(os.path.join(d, '*_2_between.png')))[-1][:-len('_2_between.png')]
def load(k): return np.asarray(Image.open(f'{st}_{k}.png').convert('RGB')).astype(int)[226:306, 564:640]
g1, bt, g3 = load('1_game'), load('2_between'), load('3_game')
drawn = moved = ghost = hole = 0
for c in ((255, 64, 64), (64, 255, 64), (64, 64, 255), (255, 255, 64)):
    a, b, e = [np.abs(x - np.array(c)).max(2) <= 30 for x in (g1, bt, g3)]
    drawn += int(a.sum()); moved += int((a != e).sum())
    ghost += int((b & ~a & ~e).sum()); hole += int((a & e & ~b).sum())
print(f'backdrop: {drawn} pixels drawn, {moved} changed from the game frame to the next; in the in-between frame {ghost} '
      f'where neither game frame has them and {hole} missing where both have them',
      'the tick was shown twice: no test' if moved == 0 else 'OK' if drawn > 1500 and moved > 60 and ghost + hole <= 16 else 'WRONG')
