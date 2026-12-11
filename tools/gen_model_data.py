#!/usr/bin/env python3
"""Emit a C source that embeds a .tflite flatbuffer as a byte array."""
import argparse


def main():
    p = argparse.ArgumentParser()
    p.add_argument("input")
    p.add_argument("output")
    p.add_argument("--symbol", default="cofilite_model_tflite")
    args = p.parse_args()

    with open(args.input, "rb") as f:
        data = f.read()

    with open(args.output, "w") as f:
        f.write("/* Generated from %s, do not edit. */\n" % args.input)
        f.write("#include <stdint.h>\n\n")
        f.write("const unsigned char %s[] __attribute__((aligned(16))) = {\n" % args.symbol)
        for i in range(0, len(data), 12):
            chunk = data[i:i + 12]
            f.write("    " + ",".join("0x%02X" % b for b in chunk) + ",\n")
        f.write("};\n\n")
        f.write("const unsigned int %s_len = %uu;\n" % (args.symbol, len(data)))


if __name__ == "__main__":
    main()