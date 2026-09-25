package com.strata.client;

/** Mirrors src/common/status.h. The numeric codes are part of the protocol. */
public final class Status {

  public enum Code {
    OK(0), INVALID_ARGUMENT(1), NOT_FOUND(2), CORRUPTION(3), IO_ERROR(4),
    UNAVAILABLE(5), TIMEOUT(6), NOT_SUPPORTED(7), INTERNAL(8);

    public final int value;

    Code(int v) { this.value = v; }

    public static Code of(int v) {
      for (Code c : values()) {
        if (c.value == v) return c;
      }
      return INTERNAL;
    }
  }

  private final Code code;
  private final String message;

  private Status(Code c, String m) { this.code = c; this.message = m; }

  public static Status ok() { return new Status(Code.OK, ""); }

  public static Status of(Code c, String m) { return new Status(c, m); }

  public boolean isOk() { return code == Code.OK; }

  public Code code() { return code; }

  public String message() { return message; }

  /**
   * Whether reissuing the identical request may succeed. Corruption is absent
   * deliberately: it is worth retrying at a different replica but never at the
   * same one, and the coordinator makes that distinction itself.
   */
  public boolean isRetryable() {
    return code == Code.IO_ERROR || code == Code.UNAVAILABLE || code == Code.TIMEOUT;
  }

  @Override
  public String toString() {
    if (isOk()) return "ok";
    return code.name().toLowerCase() + (message.isEmpty() ? "" : ": " + message);
  }

  public static Status decode(Wire.Reader r) {
    int c = r.u8();
    String m = r.str();
    return c == 0 ? ok() : new Status(Code.of(c), m);
  }

  /** Thrown when a cell returns a non-OK status the caller did not handle. */
  public static final class StrataException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    public final transient Status status;

    public StrataException(Status s) {
      super(s.toString());
      this.status = s;
    }
  }
}
