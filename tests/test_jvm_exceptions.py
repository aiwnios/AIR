"""Verify actual JVM exception dispatch from the public AIR classfile API."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("emit", type=Path)
parser.add_argument("--java", required=True)
parser.add_argument("--javac", required=True)
args = parser.parse_args()
with tempfile.TemporaryDirectory() as work:
    subprocess.run([args.emit.resolve()], cwd=work, check=True)
    (Path(work) / "Hooks.java").write_text("""
public class Hooks {
  static class Guest extends RuntimeException {}
  public static long run(long mode) {
    if (mode == 3) throw new ArithmeticException();
    if (mode < 3) throw new Guest();
    return 31;
  }
  public static long caught(long mode) {
    if (mode == 2) throw new Guest();
    return 29;
  }
  public static void main(String[] args) {
    if (Exceptions.run(0) != 19 || Exceptions.run(1) != 42 ||
        Exceptions.run(2) != 81 || Exceptions.run(4) != 31) throw new AssertionError();
    try { Exceptions.run(3); throw new AssertionError(); }
    catch (ArithmeticException expected) {}
  }
}
""")
    subprocess.run([args.javac, "Hooks.java"], cwd=work, check=True)
    subprocess.run([args.java, "-Xverify:all", "Hooks"], cwd=work, check=True)
