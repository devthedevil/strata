package com.strata.client;

import java.io.Closeable;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;

/** One TCP connection to a storage cell, speaking the framed protocol. */
public final class CellClient implements Closeable {

  public static final int PING = 1;
  public static final int STATUS = 2;
  public static final int LIST_SEGMENTS = 3;
  public static final int CREATE_SEGMENT = 4;
  public static final int DROP_SEGMENT = 5;
  public static final int DESCRIBE_SEGMENT = 6;
  public static final int LOAD = 7;
  public static final int CREATE_FILE = 8;
  public static final int SCAN = 9;
  public static final int BACKUP_PLAN = 10;
  public static final int FETCH_EXTENT = 11;
  public static final int METRICS = 12;
  public static final int FAILPOINT = 13;
  public static final int LOG_LEVEL = 14;

  private final Socket socket;
  private final DataInputStream in;
  private final OutputStream out;
  private final String endpoint;

  private CellClient(Socket s, String endpoint) throws IOException {
    this.socket = s;
    this.endpoint = endpoint;
    this.in = new DataInputStream(s.getInputStream());
    this.out = s.getOutputStream();
  }

  /**
   * Connects with a bounded deadline. The timeout covers the connect and every
   * subsequent read, so a cell that accepts and then stops talking still trips
   * it rather than holding the query forever.
   */
  public static CellClient connect(String endpoint, int timeoutMs) throws IOException {
    int colon = endpoint.lastIndexOf(':');
    if (colon < 0) throw new IOException("endpoint must be host:port, got " + endpoint);
    String host = endpoint.substring(0, colon);
    int port = Integer.parseInt(endpoint.substring(colon + 1));

    Socket s = new Socket();
    s.connect(new InetSocketAddress(host, port), timeoutMs);
    s.setSoTimeout(timeoutMs);
    s.setTcpNoDelay(true);
    return new CellClient(s, endpoint);
  }

  public String endpoint() { return endpoint; }

  /** Sends one request and returns the reply payload, status included. */
  public Wire.Reader call(int type, byte[] payload) throws IOException {
    Wire.writeFrame(out, type, payload);
    return new Wire.Reader(Wire.readFrame(in));
  }

  /** Sends one request and throws if the cell reports a failure. */
  public Wire.Reader callChecked(int type, byte[] payload) throws IOException {
    Wire.Reader r = call(type, payload);
    Status s = Status.decode(r);
    if (!s.isOk()) throw new Status.StrataException(s);
    return r;
  }

  @Override
  public void close() {
    try {
      socket.close();
    } catch (IOException ignored) {
      // Closing a socket that is already gone is not worth reporting.
    }
  }
}
