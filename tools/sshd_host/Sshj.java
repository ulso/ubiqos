import net.schmizz.sshj.SSHClient;
import net.schmizz.sshj.sftp.*;
import net.schmizz.sshj.transport.verification.PromiscuousVerifier;
import net.schmizz.sshj.xfer.FileSystemFile;
import java.nio.file.*; import java.util.*;

// sshj, which Mountain Duck and Cyberduck speak SSH with, against sshd. See README.md.
//   java -cp JARS Sshj.java HOST PORT DIRECTORY-TO-MAKE LOCAL-DIRECTORY, and TEST_PASS
public class Sshj {
  static int bad = 0;
  interface Job { boolean run() throws Exception; }
  static void check(String n, Job j) {
    long t = System.nanoTime(); String why = ""; boolean ok = false;
    try { ok = j.run(); } catch (Throwable e) { why = e.toString(); }
    if (!ok) bad++;
    System.out.printf("%s %s  %d ms  %s%n", ok ? "ok   " : "FAIL ", n, (System.nanoTime() - t) / 1000000, why);
  }
  public static void main(String[] a) throws Exception {
    String host = a[0]; int port = Integer.parseInt(a[1]); String d = a[2]; Path w = Path.of(a[3]);
    SSHClient c = new SSHClient();
    c.addHostKeyVerifier(new PromiscuousVerifier());
    c.setTimeout(15000); c.setConnectTimeout(8000);
    check("connect and agree on keys", () -> { c.connect(host, port); return true; });
    if (!c.isConnected()) System.exit(1);
    c.getConnection().getKeepAlive().setKeepAliveInterval(1);
    check("a wrong password is refused, and the right one taken", () -> {
      try { c.authPassword("ulf", "wrong"); return false; } catch (net.schmizz.sshj.userauth.UserAuthException e) { }
      c.authPassword("ulf", System.getenv("TEST_PASS")); return c.isAuthenticated(); });
    SFTPClient[] s = new SFTPClient[1];
    check("sftp", () -> { s[0] = c.newSFTPClient(); return s[0].canonicalize(".") != null; });
    check("a directory", () -> { s[0].mkdir(d); return s[0].stat(d).getType() == FileMode.Type.DIRECTORY; });
    Random r = new Random(1);
    for (int n : new int[]{0, 1, 5000, 300000, 2000000}) {
      byte[] b = new byte[n]; r.nextBytes(b); Files.write(w.resolve("up"), b);
      check(n + " bytes there and back", () -> {
        s[0].put(new FileSystemFile(w.resolve("up").toFile()), d + "/f" + n);
        s[0].get(d + "/f" + n, new FileSystemFile(w.resolve("down").toFile()));
        return Arrays.equals(b, Files.readAllBytes(w.resolve("down"))); });
    }
    check("read ahead, as a mounted disk does", () -> {
      try (RemoteFile f = s[0].open(d + "/f300000"); java.io.InputStream in = f.new ReadAheadRemoteFileInputStream(16)) { return in.readAllBytes().length == 300000; } });
    check("write unconfirmed, as a mounted disk does", () -> {
      byte[] b = new byte[200000]; r.nextBytes(b);
      try (RemoteFile f = s[0].open(d + "/un", EnumSet.of(OpenMode.WRITE, OpenMode.CREAT, OpenMode.TRUNC)); java.io.OutputStream o = f.new RemoteFileOutputStream(0, 16)) { for (int i = 0; i < b.length; i += 32768) o.write(b, i, Math.min(32768, b.length - i)); }
      try (RemoteFile f = s[0].open(d + "/un"); java.io.InputStream in = f.new RemoteFileInputStream()) { return Arrays.equals(in.readAllBytes(), b); } });
    check("listing, with sizes", () -> { List<RemoteResourceInfo> l = s[0].ls(d); long z = 0; for (RemoteResourceInfo i : l) z += i.getAttributes().getSize(); return l.size() == 6 && z == 2505001; });
    check("rename and remove", () -> { s[0].rename(d + "/un", d + "/on"); s[0].rm(d + "/on"); return s[0].statExistence(d + "/on") == null; });
    check("times and rights set do no harm", () -> { try { s[0].setattr(d + "/f1", new FileAttributes.Builder().withAtimeMtime(1, 2).withPermissions(0644).build()); } catch (SFTPException e) { System.out.println("      (" + e + ")"); } return s[0].stat(d + "/f1").getSize() == 1; });
    check("a second channel is refused, and the first none the worse", () -> {
      try (SFTPClient t = c.newSFTPClient()) { return false; } catch (net.schmizz.sshj.connection.channel.OpenFailException e) { return s[0].stat(d) != null; } });
    check("idle three seconds with keepalives, and still there", () -> { Thread.sleep(3200); return s[0].stat(d) != null; });
    check("all removed", () -> { for (RemoteResourceInfo i : s[0].ls(d)) s[0].rm(i.getPath()); s[0].rmdir(d); return s[0].statExistence(d) == null; });
    check("close sftp, and open it again", () -> { s[0].close(); try (SFTPClient t = c.newSFTPClient()) { return t.statExistence("/sd") != null; } });
    c.disconnect();
    System.out.println(bad + " failed"); System.exit(bad);
  }
}
