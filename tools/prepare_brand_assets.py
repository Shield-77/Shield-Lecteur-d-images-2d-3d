"""Prepare the generated Shield Photo artwork for Nintendo 3DS packaging."""

from pathlib import Path

from PIL import Image


ROOT = Path(__file__).resolve().parent.parent
MASTER = ROOT / "assets" / "shield-photo-brand-master.png"


def main():
    with Image.open(MASTER) as source:
        source = source.convert("RGBA")
        source.resize((256, 128), Image.Resampling.LANCZOS).save(
            ROOT / "banner.png", optimize=True
        )

        # The left square of the artwork contains the photo shield alone.
        side = min(round(source.width * 0.44), source.height)
        left = round(source.width * 0.02)
        top = (source.height - side) // 2
        source.crop((left, top, left + side, top + side)).resize(
            (48, 48), Image.Resampling.LANCZOS
        ).save(ROOT / "icon.png", optimize=True)

    print("Prepared banner.png (256x128) and icon.png (48x48).")


if __name__ == "__main__":
    main()
