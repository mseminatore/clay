"""Generate examples/clay_banner.json, the animation banner_demo2.clay plays, in
ASCII Motion's JSON export format
(frames[].{title,duration,content[],colors.foreground{"x,y": "#hex"}}, canvas{width,height})."""
import json, sys

W, H = 62, 8
BODY, MOUTH, SPARK, TRAIL, WORD, SHINE, TAG = "#D2691E", "#FF6B6B", "#56D6D6", "#808080", "#11A8CD", "#C8FFFF", "#808080"

def new_canvas():
    return [[" "] * W for _ in range(H)], {}

def put(cv, col, text, x, y, color=None):
    for i, ch in enumerate(text):
        cx = x + i
        if ch != " " and 0 <= cx < W and 0 <= y < H:
            cv[0][y][cx] = ch
            if color: cv[1][f"{cx},{y}"] = color
            else: cv[1].pop(f"{cx},{y}", None)

def sprite(cv, x, bottom, eyes="o", mouth="__", squash=False):
    if squash:
        rows = [".------------.", f"|  {eyes}   {mouth}  {eyes}  |", "'------------'"]
        top = bottom - 2; xo = x - 1
    else:
        rows = [".----------.", f"|  {eyes}    {eyes}  |", f"|   {mouth:^4}   |", "'----------'"]
        top = bottom - 3; xo = x
    for r, line in enumerate(rows):
        y = top + r
        for i, ch in enumerate(line):
            if ch == " ": continue
            cx = xo + i
            if not (0 <= cx < W): continue
            cv[0][y][cx] = ch
            col = BODY
            if r == 1 and ch not in "|": col = None                 # eyes: default (white)
            if r == (2 if not squash else 1) and ch in "_.u~w": col = MOUTH
            if ch == "|" or r in (0, len(rows) - 1): col = BODY
            if col: cv[1][f"{cx},{y}"] = col
            else: cv[1].pop(f"{cx},{y}", None)

def shadow(cv, x, size):
    s = "=" * size
    put(cv, None, s, x + 6 - size // 2, H - 1, TRAIL)

LETTERS = {
 "C": [" ####", "#    ", "#    ", "#    ", " ####"],
 "L": ["#    ", "#    ", "#    ", "#    ", "#####"],
 "A": [" ### ", "#   #", "#####", "#   #", "#   #"],
 "Y": ["#   #", " # # ", "  #  ", "  #  ", "  #  "],
}
WX, WY, LW = 26, 1, 7   # wordmark origin, letter pitch

def wordmark(cv, upto, shine_col=None):
    for i, ch in enumerate("CLAY"[:upto]):
        for r, line in enumerate(LETTERS[ch]):
            for c, g in enumerate(line):
                if g == "#":
                    x = WX + i * LW + c
                    col = SHINE if shine_col is not None and abs(x - shine_col) <= 1 else WORD
                    cv[0][WY + r][x] = "#"; cv[1][f"{x},{WY + r}"] = col

def finish(cv, duration, title):
    lines = ["".join(r).rstrip() for r in cv[0]]
    while lines and lines[-1] == "": lines.pop()
    return {"title": title, "duration": duration, "content": lines, "colors": {"foreground": dict(cv[1])}}

frames = []
def add(cv, dur): frames.append(finish(cv, dur, f"Frame {len(frames)}"))

GROUND = H - 2  # sprite bottom row
LAND = 6

# 1. hops in from the left edge (clipped at column 0)
for x, h in [(-11, 3), (-7, 3), (-3, 2), (1, 1)]:
    cv = new_canvas(); sprite(cv, x, GROUND - h, eyes="^", mouth="o"); shadow(cv, x, 6 - h)
    if h < 3: put(cv, None, "~", x - 2, GROUND - h - 1, TRAIL)
    add(cv, 70)
cv = new_canvas(); sprite(cv, 3, GROUND - 1, eyes="^", mouth="o"); shadow(cv, 3, 4); add(cv, 70)
# 2. landing: squash, then settle
cv = new_canvas(); sprite(cv, LAND, GROUND, eyes=">", mouth="_", squash=True); shadow(cv, LAND, 12); add(cv, 130)
cv = new_canvas(); sprite(cv, LAND, GROUND, eyes="o"); shadow(cv, LAND, 10); add(cv, 120)
# 3. blink
for eyes, dur in [("-", 90), ("o", 160)]:
    cv = new_canvas(); sprite(cv, LAND, GROUND, eyes=eyes); shadow(cv, LAND, 10); add(cv, dur)
# 4. happy + sparkles, wordmark builds letter by letter
sparks = [("*", 3, 1), ("+", 19, 2), ("*", 17, 0), ("+", 2, 3)]
for n in range(1, 5):
    cv = new_canvas(); sprite(cv, LAND, GROUND, eyes="^", mouth="u"); shadow(cv, LAND, 10)
    for k, (ch, sx, sy) in enumerate(sparks[:n]): put(cv, None, ch, sx, sy, SPARK)
    wordmark(cv, n); add(cv, 110)
# 5. shine sweeps across the wordmark
for sc in range(WX - 2, WX + 4 * LW + 3, 4):
    cv = new_canvas(); sprite(cv, LAND, GROUND, eyes="^", mouth="u"); shadow(cv, LAND, 10)
    for ch, sx, sy in sparks: put(cv, None, ch, sx, sy, SPARK)
    wordmark(cv, 4, sc); add(cv, 45)
# 6. tagline types in, sparkles fade
tag = "a prototype-based language"
for n in (8, 17, len(tag)):
    cv = new_canvas(); sprite(cv, LAND, GROUND, eyes="^", mouth="u"); shadow(cv, LAND, 10)
    wordmark(cv, 4); put(cv, None, tag[:n], WX, 7 - 0, TAG); add(cv, 90)
# final hold (eyes open)
cv = new_canvas(); sprite(cv, LAND, GROUND, eyes="o", mouth="u"); shadow(cv, LAND, 10)
wordmark(cv, 4); put(cv, None, tag, WX, 7, TAG); add(cv, 600)

anim = {
  "metadata": {"exportedAt": "2026-12-09T00:00:00Z", "exportVersion": "1.0.0", "appVersion": "n/a",
               "description": "Brickie hops in and the CLAY wordmark builds", "title": "clay-banner",
               "frameCount": len(frames), "canvasSize": {"width": W, "height": H}},
  "canvas": {"width": W, "height": H, "backgroundColor": "#000000"},
  "animation": {"frameRate": 12, "looping": False, "currentFrame": 0},
  "frames": frames,
}
import copy, os

# usage: python3 make_anim.py [animation.json] [readable.json]
#   animation.json  default: clay_banner.json next to this script
#   readable.json   optional: also write the "human readable" export style
#                   (colors as JSON strings + contentString), for testing players
out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "clay_banner.json")
json.dump(anim, open(out, "w"), indent=1)
print(f"wrote {out}: {len(frames)} frames, {sum(f['duration'] for f in frames)} ms")

if len(sys.argv) > 2:
    a2 = copy.deepcopy(anim)
    for f in a2["frames"]:
        f["contentString"] = "\n".join(f["content"]); f["colors"]["foreground"] = json.dumps(f["colors"]["foreground"])
    json.dump(a2, open(sys.argv[2], "w"), indent=1)
    print(f"wrote {sys.argv[2]} (readable style)")
