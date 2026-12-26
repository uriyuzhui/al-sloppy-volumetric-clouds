"""Compare --morphology capture directories at a fixed resolution."""
import argparse
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw


VIEWS = ("below", "inside", "above", "turn", "return", "held", "transition", "orbit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("runs", type=Path, nargs="+")
    parser.add_argument("--res", default="960x540")
    parser.add_argument("--identical", action="store_true", help="Require identical RGBA across runs")
    args = parser.parse_args()
    width, height = map(int, args.res.split("x"))
    args.output.mkdir(parents=True, exist_ok=True)
    w = min(width, 480)
    h = round(height*w/width)
    summits = [(folder/"summit.rgba").exists() for folder in args.runs]
    if any(summits) and not all(summits):
        parser.error("Keep the storm and standard runs separate")
    views = VIEWS + (("summit",) if all(summits) else ())
    if args.identical and len(args.runs)<2:
        parser.error("Identity checks need at least two capture directories")
    size = (w*len(args.runs), (h+24)*len(views))
    overview, crops = Image.new("RGB", size), Image.new("RGB", size)
    errors = []
    for row, view in enumerate(views):
        for column, folder in enumerate(args.runs):
            raw = (folder/(view+".rgba")).read_bytes()
            if len(raw) != width*height*4:
                raise ValueError(f"Wrong dimensions for {folder}/{view}")
            if column == 0:
                reference = raw
            elif args.identical and raw != reference:
                errors.append(f"{folder}/{view}")
            frame = Image.frombytes("RGBA", (width, height), raw).convert("RGB")
            if view == "return":
                # Compare each reversal to its own settled frame, not to another renderer.
                held = Image.frombytes("RGBA", (width, height), (folder/"held.rgba").read_bytes())
                diff = np.abs(np.asarray(frame, dtype=np.int16)-np.asarray(held)[:, :, :3])
                print(f"{folder} reversal vs held RGB MAE {diff.mean():.3f}/255")
            x, y = (width-w)//2, (height-h)//2
            for sheet, picture in ((overview, frame.resize((w, h), Image.Resampling.LANCZOS)),
                                   (crops, frame.crop((x, y, x+w, y+h)))):
                left, top = column*w, row*(h+24)
                label = f"{folder.parent.name}/{folder.name}  {view}"
                ImageDraw.Draw(sheet).text((left+4, top+4), label, fill="white")
                sheet.paste(picture, (left, top+24))
    overview.save(args.output/"overview.png")
    crops.save(args.output/"crops.png")
    if errors:
        raise SystemExit("Different frames: " + ", ".join(errors))


if __name__ == "__main__":
    main()
