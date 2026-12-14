import air.runtime.AirWordClass;
import air.runtime.AirWordClass.Block;
import air.runtime.AirWordClass.Exit;
import air.runtime.AirWordClass.Function;
import air.runtime.AirWordClass.Op;
import air.runtime.AirWordClass.Type;
import air.runtime.AirWordClass.Value;
import java.lang.classfile.ClassFile;
import java.lang.classfile.Opcode;
import java.lang.classfile.instruction.BranchInstruction;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;

import static air.runtime.AirWordClass.Exit.*;
import static air.runtime.AirWordClass.Op.*;
import static air.runtime.AirWordClass.Type.*;

public final class JvmPredicateBranchOracle {
    private static final Op[] INTS = {EQ, NE, SLT, SLE, SGT, SGE, ULT, ULE, UGT, UGE};
    private static final Op[] FLOATS = {FEQ, FNE, FLT, FLE, FGT, FGE};
    private static final long[] WORDS = {Long.MIN_VALUE, Long.MIN_VALUE + 1, -2, -1, 0, 1, 2, (1L << 32),
            Long.MAX_VALUE - 1, Long.MAX_VALUE};
    private static final double[] DOUBLES = {-Double.POSITIVE_INFINITY, -Double.MAX_VALUE, -1.0,
            -Double.MIN_VALUE, -0.0, +0.0, Double.MIN_VALUE, 1.0, Double.MAX_VALUE, Double.POSITIVE_INFINITY,
            Double.NaN, Double.longBitsToDouble(0xfff8000000000033L)};

    private static Value v(Op op, int a, int b, long imm) {
        return new Value(op, a, b, imm);
    }

    private static String tag(Op op, Exit exit) {
        return op.name() + exit.name();
    }

    private static Block leaf(Op op, long imm) {
        return new Block(List.of(v(op, 0, 0, imm)), RET, 0, 0, 0);
    }

    private static Function test(Op op, Type type, Exit exit, boolean materialized) {
        var prefix = new ArrayList<Value>();
        prefix.add(v(ARG, 0, 0, 0));
        if (op != ZERO)
            prefix.add(v(ARG, 0, 0, 1));
        int result = prefix.size();
        prefix.add(v(op, 0, 1, 0));
        // Here the flag is read by a distinct SSA operation and the exit.
        if (materialized)
            prefix.add(v(VSET, result, 0, 0));
        var target = materialized ? leaf(VGET, 0) : leaf(IMM, 107);
        var other = materialized ? leaf(VGET, 0) : leaf(IMM, 109);
        var args = op == ZERO ? List.of(type) : List.of(type, type);
        return new Function(tag(op, exit) + (materialized ? "Used" : ""), args.size(), 129,
                List.of(new Block(prefix, exit, result, 1, 2), target, other), List.of(), I64, args,
                java.util.Collections.nCopies(129, I64));
    }

    private static boolean intFlag(Op op, long a, long b) {
        return switch (op) {
            case EQ -> a == b;
            case NE -> a != b;
            case SLT -> a < b;
            case SLE -> a <= b;
            case SGT -> a > b;
            case SGE -> a >= b;
            case ULT -> Long.compareUnsigned(a, b) < 0;
            case ULE -> Long.compareUnsigned(a, b) <= 0;
            case UGT -> Long.compareUnsigned(a, b) > 0;
            case UGE -> Long.compareUnsigned(a, b) >= 0;
            default -> throw new AssertionError(op);
        };
    }

    private static boolean floatFlag(Op op, double a, double b) {
        return switch (op) {
            case FEQ -> a == b;
            case FNE -> a != b;
            case FLT -> a < b;
            case FLE -> a <= b;
            case FGT -> a > b;
            case FGE -> a >= b;
            default -> throw new AssertionError(op);
        };
    }

    private static long expected(Exit exit, boolean flag) {
        return ((exit == JNZ) == flag) ? 107 : 109;
    }

    private static void require(long actual, long expected, String what) {
        if (actual != expected)
            throw new AssertionError(what + " expected " + expected + ", got " + actual);
    }

    private static int conditionalCount(byte[] bytes, String method) {
        int n = 0;
        var m = ClassFile.of()
                        .parse(bytes)
                        .methods()
                        .stream()
                        .filter(f -> f.methodName().stringValue().equals(method))
                        .findFirst()
                        .orElseThrow();
        for (var el : m.code().orElseThrow()) {
            if (el instanceof BranchInstruction br && br.opcode() != Opcode.GOTO
                    && br.opcode() != Opcode.GOTO_W)
                ++n;
        }
        return n;
    }

    public static void main(String[] args) throws Throwable {
        boolean structural = args.length == 0;
        var functions = new ArrayList<Function>();
        for (var exit : List.of(JZ, JNZ)) {
            functions.add(test(ZERO, I64, exit, false));
            functions.add(test(ZERO, I64, exit, true));
            for (var op : INTS) {
                functions.add(test(op, I64, exit, false));
                functions.add(test(op, I64, exit, true));
            }
            for (var op : FLOATS) {
                functions.add(test(op, F64, exit, false));
                functions.add(test(op, F64, exit, true));
            }
        }
        var bytes = AirWordClass.emitModule("AirPredicates", functions);
        var klass = MethodHandles.lookup().defineClass(bytes);
        var lookup = MethodHandles.publicLookup();
        var rng = new Random(12345);
        long checks = 0;
        for (var exit : List.of(JZ, JNZ)) {
            var zero =
                    lookup.findStatic(klass, tag(ZERO, exit), MethodType.methodType(long.class, long.class));
            var usedZero = lookup.findStatic(klass, tag(ZERO, exit) + "Used", zero.type());
            for (long a : WORDS) {
                require((long) zero.invokeExact(a), expected(exit, a == 0), "zero");
                require((long) usedZero.invokeExact(a), a == 0 ? 1 : 0, "zero value");
                checks += 2;
            }
            for (var op : INTS) {
                var branch = lookup.findStatic(
                        klass, tag(op, exit), MethodType.methodType(long.class, long.class, long.class));
                var used = lookup.findStatic(klass, tag(op, exit) + "Used", branch.type());
                for (long a : WORDS)
                    for (long b : WORDS) {
                        var flag = intFlag(op, a, b);
                        require((long) branch.invokeExact(a, b), expected(exit, flag), tag(op, exit));
                        require((long) used.invokeExact(a, b), flag ? 1 : 0, tag(op, exit) + " value");
                        checks += 2;
                    }
                for (int i = 0; i < 256; ++i) {
                    var a = rng.nextLong();
                    var b = rng.nextLong();
                    require((long) branch.invokeExact(a, b), expected(exit, intFlag(op, a, b)),
                            tag(op, exit));
                    ++checks;
                }
            }
            for (var op : FLOATS) {
                var branch = lookup.findStatic(
                        klass, tag(op, exit), MethodType.methodType(long.class, double.class, double.class));
                var used = lookup.findStatic(klass, tag(op, exit) + "Used", branch.type());
                for (double a : DOUBLES)
                    for (double b : DOUBLES) {
                        var flag = floatFlag(op, a, b);
                        require((long) branch.invokeExact(a, b), expected(exit, flag), tag(op, exit));
                        require((long) used.invokeExact(a, b), flag ? 1 : 0, tag(op, exit) + " value");
                        checks += 2;
                    }
                for (int i = 0; i < 256; ++i) {
                    var a = Double.longBitsToDouble(rng.nextLong());
                    var b = Double.longBitsToDouble(rng.nextLong());
                    require((long) branch.invokeExact(a, b), expected(exit, floatFlag(op, a, b)),
                            tag(op, exit));
                    ++checks;
                }
            }
        }
        System.out.println("Predicate results: " + checks + " signed/unsigned/FP/NaN/zero checks");
        if (structural) {
            for (var f : functions)
                require(conditionalCount(bytes, f.name()), f.name().endsWith("Used") ? 2 : 1,
                        f.name() + " conditional count");
            System.out.println(
                    "Predicate bytecode: all 34 branch-only cases fused, 34 escaping results still materialized");
        }
    }
}
