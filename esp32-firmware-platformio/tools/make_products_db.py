"""
Build data/products.db (the cart's OFFLINE product list) from products.json.

Why: the cart downloads products from Firebase automatically, but on the very
first start it may have no Wi-Fi. Uploading this file gives it a product list
right away.

Usage (from the firmware folder):
    python tools/make_products_db.py ../products.json
    pio run -t uploadfs        <- WARNING: this also erases any saved session
                                  and upload queue on the ESP32

Accepts both product formats used in this project:
    { "products": { "<barcode>": { "name", "price", "stock" } } }
    { "products": { "<barcode>": { "sku", "item_description", "unit_price" } } }
"""
import json
import struct
import sys
from decimal import Decimal, ROUND_HALF_UP
from pathlib import Path

HEADER = struct.Struct("<4sHHI24s")   # must match ProductDbHeader (36 bytes)
RECORD = struct.Struct("<24s64si")    # must match ProductRecord   (92 bytes)


def to_centavos(value):
    # Decimal avoids floating point rounding errors (8.05 -> 805 exactly)
    d = Decimal(str(value).replace(",", "").strip())
    return int((d * 100).quantize(Decimal("1"), rounding=ROUND_HALF_UP))


def fit(text, size):
    raw = text.encode("utf-8")[: size - 1]
    return raw.decode("utf-8", "ignore").encode("utf-8")  # never cut a character in half


def main():
    src = Path(sys.argv[1] if len(sys.argv) > 1 else "../products.json")
    out = Path(__file__).resolve().parent.parent / "data" / "products.db"
    data = json.loads(src.read_text(encoding="utf-8"))
    products = data.get("products", data)
    records, skipped = [], 0
    for key, p in products.items():
        barcode = str(key).strip()
        name = p.get("name") or p.get("item_description") or p.get("description") or "Unknown Item"
        price = p.get("price", p.get("unit_price"))
        if not (3 <= len(barcode) <= 23) or price is None:
            skipped += 1
            continue
        try:
            cents = to_centavos(price)
        except Exception:
            skipped += 1
            continue
        if cents < 0:
            skipped += 1
            continue
        records.append(RECORD.pack(fit(barcode, 24), fit(str(name).strip(), 64), cents))
    out.parent.mkdir(exist_ok=True)
    with open(out, "wb") as f:
        f.write(HEADER.pack(b"CPDB", 1, RECORD.size, len(records), b"file"))
        for r in records:
            f.write(r)
    print(f"Wrote {out} with {len(records)} products ({skipped} skipped)")


if __name__ == "__main__":
    main()
