package com.strata.client;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Little-endian wire codec, byte for byte identical to src/common/slice.h.
 *
 * <p>The two implementations are separate on purpose: the storage cells are C++
 * and the database tier is Java, so the format is the contract between them.
 * {@code FormatCrossCheckTest} reads files written by the C++ side to keep the
 * two honest.
 */
public final class Wire {

  /** Growable little-endian writer. */
  public static final class Buf {
    private byte[] b = new byte[64];
    private int n = 0;

    private void need(int k) {
      if (n + k > b.length) {
        int cap = Math.max(b.length * 2, n + k);
        byte[] nb = new byte[cap];
        System.arraycopy(b, 0, nb, 0, n);
        b = nb;
      }
    }

    public Buf u8(int v) { need(1); b[n++] = (byte) v; return this; }

    public Buf u16(int v) { need(2); b[n++] = (byte) v; b[n++] = (byte) (v >>> 8); return this; }

    public Buf u32(long v) {
      need(4);
      for (int i = 0; i < 4; i++) b[n++] = (byte) (v >>> (8 * i));
      return this;
    }

    public Buf u64(long v) {
      need(8);
      for (int i = 0; i < 8; i++) b[n++] = (byte) (v >>> (8 * i));
      return this;
    }

    public Buf f64(double v) { return u64(Double.doubleToRawLongBits(v)); }

    public Buf str(String s) {
      byte[] raw = s.getBytes(StandardCharsets.UTF_8);
      u32(raw.length);
      need(raw.length);
      System.arraycopy(raw, 0, b, n, raw.length);
      n += raw.length;
      return this;
    }

    public byte[] toBytes() {
      byte[] out = new byte[n];
      System.arraycopy(b, 0, out, 0, n);
      return out;
    }

    public int size() { return n; }
  }

  /**
   * Bounds-checked reader. Every accessor throws rather than reading past the
   * end, because these bytes come off a socket or off a disk and neither is
   * trusted to be well formed.
   */
  public static final class Reader {
    private final byte[] b;
    private int pos;
    private final int end;

    public Reader(byte[] b) { this(b, 0, b.length); }

    public Reader(byte[] b, int off, int len) {
      this.b = b;
      this.pos = off;
      this.end = off + len;
    }

    public int remaining() { return end - pos; }

    public int position() { return pos; }

    public void skip(int k) { need(k); pos += k; }

    private void need(int k) {
      if (k < 0 || pos + k > end) {
        throw new FormatException("truncated input: wanted " + k + " byte(s), have " + remaining());
      }
    }

    public int u8() { need(1); return b[pos++] & 0xFF; }

    public int u16() { need(2); return (b[pos++] & 0xFF) | ((b[pos++] & 0xFF) << 8); }

    public long u32() {
      need(4);
      long v = 0;
      for (int i = 0; i < 4; i++) v |= (long) (b[pos++] & 0xFF) << (8 * i);
      return v;
    }

    public int u32AsInt() {
      long v = u32();
      if (v > Integer.MAX_VALUE) throw new FormatException("length does not fit in an int: " + v);
      return (int) v;
    }

    public long u64() {
      need(8);
      long v = 0;
      for (int i = 0; i < 8; i++) v |= (long) (b[pos++] & 0xFF) << (8 * i);
      return v;
    }

    public double f64() { return Double.longBitsToDouble(u64()); }

    public String str() {
      int len = u32AsInt();
      need(len);
      String s = new String(b, pos, len, StandardCharsets.UTF_8);
      pos += len;
      return s;
    }

    public byte[] bytes(int len) {
      need(len);
      byte[] out = new byte[len];
      System.arraycopy(b, pos, out, 0, len);
      pos += len;
      return out;
    }

    /** Underlying array, for zero-copy checksum and bit-unpack over a window. */
    public byte[] array() { return b; }
  }

  /** Raised for any malformed on-disk or on-wire structure. */
  public static final class FormatException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    public FormatException(String m) { super(m); }
  }

  // ------------------------------------------------------------- framing
  // [u32 length][u8 type][payload], matching src/net/transport.cc.

  public static final int MAX_FRAME = 64 << 20;

  public static void writeFrame(OutputStream out, int type, byte[] payload) throws IOException {
    if (payload.length + 1 > MAX_FRAME) throw new IOException("frame too large");
    Buf head = new Buf();
    head.u32(payload.length + 1);
    head.u8(type);
    out.write(head.toBytes());
    out.write(payload);
    out.flush();
  }

  public static byte[] readFrame(DataInputStream in) throws IOException {
    byte[] head = new byte[5];
    in.readFully(head);
    long len = 0;
    for (int i = 0; i < 4; i++) len |= (long) (head[i] & 0xFF) << (8 * i);
    if (len <= 0 || len > MAX_FRAME) throw new IOException("frame length out of range: " + len);
    byte[] payload = new byte[(int) len - 1];
    if (payload.length > 0) in.readFully(payload);
    return payload;
  }

  public static List<String> splitCsv(String s) {
    List<String> out = new ArrayList<>();
    for (String part : s.split(",")) {
      String t = part.trim();
      if (!t.isEmpty()) out.add(t);
    }
    return out;
  }

  private Wire() {}
}
