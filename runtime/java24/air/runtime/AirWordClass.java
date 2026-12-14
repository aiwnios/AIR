package air.runtime;

import java.lang.classfile.ClassFile;
import java.lang.classfile.CodeBuilder;
import java.lang.classfile.Label;
import java.lang.constant.ClassDesc;
import java.lang.constant.DynamicConstantDesc;
import java.lang.constant.MethodTypeDesc;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;

import static java.lang.classfile.ClassFile.ACC_PUBLIC;
import static java.lang.classfile.ClassFile.ACC_STATIC;
import static java.lang.constant.ConstantDescs.BSM_CLASS_DATA_AT;
import static java.lang.constant.ConstantDescs.CD_MethodHandle;
import static java.lang.constant.ConstantDescs.CD_double;
import static java.lang.constant.ConstantDescs.CD_long;

/**
 * JVM-resident emitter for the i64/f64 scalar subset of AIR. SSA value numbers
 * are local to each block; mutable virtual variables connect blocks. This
 * interface takes checked AIR operations, never frontend tokens or syntax.
 */
public final class AirWordClass {
    public enum Op {
        ARG,
        IMM,
        COPY,
        VGET,
        VSET,
        ZERO,
        NEG,
        BNOT,
        ADD,
        SUB,
        MUL,
        SDIV,
        SMOD,
        UDIV,
        UMOD,
        SEXT,
        ZEXT,
        AND,
        OR,
        XOR,
        SHL,
        SHR,
        SAR,
        EQ,
        NE,
        SLT,
        SLE,
        SGT,
        SGE,
        ULT,
        ULE,
        UGT,
        UGE,
        CALL,
        LOAD,
        STORE,
        FLOAD,
        FSTORE,
        FRAME_ADDR,
        FIMM,
        FNEG,
        FADD,
        FSUB,
        FMUL,
        FDIV,
        FEQ,
        FNE,
        FLT,
        FLE,
        FGT,
        FGE,
        I2F,
        U2F,
        F2I,
        F2U
    }

    public enum Exit { RET, JUMP, JZ, JNZ }

    public record Value(Op op, int a, int b, long imm) {}

    public record Block(List<Value> code, Exit exit, int value, int target, int other) {
        public Block {
            code = List.copyOf(code);
        }
    }

    /** Targets a method by module index; arguments are block-local AIR SSA ids. */
    public record Call(int target, List<Integer> args) {
        public Call {
            args = List.copyOf(args);
        }
    }

    /** A half-open protected block range with a typed JVM landing pad.
     * Entry at the target block has an empty operand stack; normal AIR
     * registers stay in their method-local slots across the exceptional edge. */
    public record ExceptionRegion(int first, int end, int target, ClassDesc type) {}

    public enum Type { I64, F64 }

    public record Function(String name, int argc, int variables, List<Block> blocks, List<Call> calls,
            Type result, List<Type> arguments, List<Type> locals, List<ExceptionRegion> exceptions) {
        public Function {
            exceptions = List.copyOf(exceptions);
            blocks = List.copyOf(blocks);
            calls = List.copyOf(calls);
            arguments = List.copyOf(arguments);
            locals = List.copyOf(locals);
            java.util.Objects.requireNonNull(result);
            if (argc != arguments.size() || variables != locals.size())
                throw new IllegalArgumentException("Invalid AIR type vector length");
        }

        public Function(String name, int argc, int variables, List<Block> blocks, List<Call> calls) {
            this(name, argc, variables, blocks, calls, Type.I64,
                    java.util.Collections.nCopies(argc, Type.I64),
                    java.util.Collections.nCopies(variables, Type.I64), List.of());
        }

        public Function(String name, int argc, int variables, List<Block> blocks, List<Call> calls,
                Type result, List<Type> arguments, List<Type> locals) {
            this(name, argc, variables, blocks, calls, result, arguments, locals, List.of());
        }

        public Function(String name, int argc, int variables, List<Block> blocks, List<Call> calls,
                List<ExceptionRegion> exceptions) {
            this(name, argc, variables, blocks, calls, Type.I64,
                    java.util.Collections.nCopies(argc, Type.I64),
                    java.util.Collections.nCopies(variables, Type.I64), exceptions);
        }
    }

    private AirWordClass() {
    }

    public static byte[] emit(String className, String method, int argc, int variables, List<Block> blocks) {
        return emitModule(className, List.of(new Function(method, argc, variables, blocks, List.of())));
    }

    /** Emits one module, resolving calls strictly to the supplied method table. */
    public static byte[] emitModule(String className, List<Function> input) {
        return emitModule(className, input, null);
    }

    /** Optional embedding-defined static load(long,int):long and store(long,long,int):void.
     * Format: low nibble = width in bytes, bit 4 = sign extension on load.
     * A FRAME_ADDR carries the byte size of the function's frame in a and the
     * byte offset in imm. It also needs static enterFrame(int):long and
     * leaveFrame(long):void. The JVM method releases its frame on return or
     * exception. Without an embedding, memory operations are rejected. */
    public static byte[] emitModule(String className, List<Function> input, ClassDesc memory) {
        if (!identifier(className))
            throw new IllegalArgumentException("Invalid bounded JVM AIR class name");
        return emitModule(ClassDesc.of(className), input, memory, List.of());
    }

    /** Imported function slots have a signature and no body. A call to one uses
     * the corresponding exact MethodHandle in the hidden class's class-data list;
     * no Java reflection, symbol lookup or native address in the emitted method. */
    public static byte[] emitModule(
            ClassDesc owner, List<Function> input, ClassDesc memory, List<Integer> boundSlots) {
        if (!owner.isClassOrInterface())
            throw new IllegalArgumentException("Invalid bounded JVM AIR class");
        var functions = List.copyOf(input);
        if (functions.isEmpty() || functions.size() > 4096)
            throw new IllegalArgumentException("Invalid bounded JVM AIR module");
        var names = new HashSet<String>();
        int[] imports = new int[functions.size()];
        Arrays.fill(imports, -1);
        for (int i = 0; i < boundSlots.size(); i++) {
            int k = index(boundSlots.get(i), functions.size(), "import slot");
            if (imports[k] != -1)
                throw new IllegalArgumentException("Duplicate AIR import slot");
            imports[k] = i;
        }
        for (int i = 0; i < functions.size(); i++) {
            Function f = functions.get(i);
            boolean imported = imports[i] >= 0;
            if (!identifier(f.name()) || !names.add(f.name()) || f.argc() < 0 || f.argc() > 127
                    || f.variables() < 0 || f.variables() > 4096 || f.blocks().isEmpty() != imported
                    || f.blocks().size() > 4096
                    || (imported
                            && (!f.calls().isEmpty() || f.variables() != 0 || !f.exceptions().isEmpty())))
                throw new IllegalArgumentException("Invalid bounded JVM AIR method: " + f.name());
        }
        return ClassFile.of().build(owner, cb -> {
            for (int i = 0; i < functions.size(); i++)
                if (imports[i] < 0) {
                    Function f = functions.get(i);
                    cb.withMethodBody(f.name(), descriptor(f), ACC_PUBLIC | ACC_STATIC,
                            code -> body(code, f, owner, functions, memory, imports));
                }
        });
    }

    private static boolean identifier(String name) {
        return name.matches("[A-Za-z_$][A-Za-z0-9_$]*");
    }

    private static ClassDesc desc(Type t) {
        return t == Type.F64 ? CD_double : CD_long;
    }

    private static MethodTypeDesc descriptor(Function f) {
        return MethodTypeDesc.of(desc(f.result()), f.arguments().stream().map(AirWordClass::desc).toList());
    }

    private static void get(CodeBuilder code, Type t, int n) {
        if (t == Type.F64)
            code.dload(n);
        else
            code.lload(n);
    }

    private static void put(CodeBuilder code, Type t, int n) {
        if (t == Type.F64)
            code.dstore(n);
        else
            code.lstore(n);
    }

    private static void typed(CodeBuilder code, Type[] types, int id, Type expected, int base) {
        int n = index(id, types.length, "operand");
        if (types[n] != expected)
            throw new IllegalArgumentException("Invalid AIR operand type for value " + id);
        get(code, expected, base + 2 * n);
    }

    private static void body(CodeBuilder code, Function f, ClassDesc owner, List<Function> functions,
            ClassDesc memory, int[] imports) {
        int argc = f.argc(), variables = f.variables();
        List<Block> blocks = f.blocks();
        Label[] labels = blocks.stream().map(block -> code.newLabel()).toArray(Label[] ::new);
        var regions = new ArrayList<>(f.exceptions());
        if (regions.size() > 256)
            throw new IllegalArgumentException("Too many JVM AIR exception regions");
        for (var r : regions) {
            if (r.first() < 0 || r.end() <= r.first() || r.end() > labels.length || r.target() < 0
                    || r.target() >= labels.length || (r.target() >= r.first() && r.target() < r.end())
                    || !r.type().isClassOrInterface())
                throw new IllegalArgumentException("Invalid JVM AIR exception region: " + r);
        }
        // JVM dispatch takes the first matching interval. Keep the inner
        // region first; stable sorting preserves caller-defined sibling order.
        regions.sort(Comparator.comparingInt(r -> r.end() - r.first()));
        for (int i = 0; i < regions.size(); i++)
            for (int j = i + 1; j < regions.size(); j++) {
                var a = regions.get(i);
                var b = regions.get(j);
                if (a.first() < b.end() && b.first() < a.end()
                        && !(b.first() <= a.first() && a.end() <= b.end()))
                    throw new IllegalArgumentException("Partly overlapping JVM AIR exception regions");
            }
        Label end = code.newLabel();
        int base = 2 * (argc + variables);
        int frameSize = 0;
        for (var block : blocks)
            for (var value : block.code())
                if (value.op() == Op.FRAME_ADDR) {
                    if (memory == null || value.a() < 1 || value.a() > 65536 || value.imm() < 0
                            || value.imm() >= value.a() || (frameSize != 0 && frameSize != value.a()))
                        throw new IllegalArgumentException("Invalid or unbound AIR frame address");
                    frameSize = value.a();
                }
        final int frameSlot = base, resultSlot = base + 2, exceptionSlot = base + 4;
        Label begin = code.newLabel(), cleanup = code.newLabel(), handler = code.newLabel();
        if (frameSize > 0) {
            code.ldc(frameSize)
                    .invokestatic(memory, "enterFrame", MethodTypeDesc.ofDescriptor("(I)J"))
                    .lstore(frameSlot)
                    .labelBinding(begin);
            base += 6;
        }
        for (int i = 0; i < variables; i++) {
            if (f.locals().get(i) == Type.F64)
                code.dconst_0();
            else
                code.lconst_0();
            put(code, f.locals().get(i), 2 * (argc + i));
        }
        for (int k = 0; k < blocks.size(); k++) {
            Block block = blocks.get(k);
            int size = block.code().size();
            if (size > 4096)
                throw new IllegalArgumentException("Invalid JVM AIR block size");
            code.labelBinding(labels[k]);
            Type[] types = new Type[size];
            for (int i = 0; i < size; i++) {
                Value v = block.code().get(i);
                Type result = Type.I64;
                switch (v.op()) {
                    case ARG -> {
                        int n = index(v.imm(), argc, "argument");
                        result = f.arguments().get(n);
                        get(code, result, 2 * n);
                    }
                    case IMM -> code.ldc(v.imm());
                    case FIMM -> {
                        code.ldc(Double.longBitsToDouble(v.imm()));
                        result = Type.F64;
                    }
                    case VGET -> {
                        int n = index(v.imm(), variables, "variable");
                        result = f.locals().get(n);
                        get(code, result, 2 * (argc + n));
                    }
                    case CALL -> {
                        Call call = f.calls().get(index(v.imm(), f.calls().size(), "call"));
                        Function callee = functions.get(index(call.target(), functions.size(), "callee"));
                        if (call.args().size() != callee.argc())
                            throw new IllegalArgumentException("Wrong AIR call arity for " + callee.name());
                        int bound = imports[call.target()];
                        if (bound >= 0)
                            code.ldc(DynamicConstantDesc.ofNamed(
                                    BSM_CLASS_DATA_AT, "_", CD_MethodHandle, bound));
                        for (int j = 0; j < callee.argc(); j++)
                            typed(code, types, call.args().get(j), callee.arguments().get(j), base);
                        if (bound >= 0)
                            code.invokevirtual(CD_MethodHandle, "invokeExact", descriptor(callee));
                        else
                            code.invokestatic(owner, callee.name(), descriptor(callee));
                        result = callee.result();
                    }
                    case FRAME_ADDR -> code.lload(frameSlot).ldc(v.imm()).ladd();
                    case FLOAD, FSTORE -> {
                        if (memory == null || v.imm() != 8)
                            throw new IllegalArgumentException("Invalid or unbound AIR F64 memory operation");
                        typed(code, types, v.a(), Type.I64, base);
                        if (v.op() == Op.FSTORE) {
                            typed(code, types, v.b(), Type.F64, base);
                            code.invokestatic(memory, "storeF64", MethodTypeDesc.ofDescriptor("(JD)V"));
                            continue;
                        }
                        code.invokestatic(memory, "loadF64", MethodTypeDesc.ofDescriptor("(J)D"));
                        result = Type.F64;
                    }
                    case LOAD, STORE -> {
                        int mode = Math.toIntExact(v.imm());
                        int width = mode & 15;
                        if (memory == null || (width != 1 && width != 2 && width != 4 && width != 8)
                                || (mode & ~(v.op() == Op.LOAD ? 31 : 15)) != 0)
                            throw new IllegalArgumentException("Invalid or unbound AIR memory operation");
                        typed(code, types, v.a(), Type.I64, base);
                        if (v.op() == Op.STORE) {
                            typed(code, types, v.b(), Type.I64, base);
                            code.ldc(mode).invokestatic(
                                    memory, "store", MethodTypeDesc.ofDescriptor("(JJI)V"));
                            continue;
                        }
                        code.ldc(mode).invokestatic(memory, "load", MethodTypeDesc.ofDescriptor("(JI)J"));
                    }
                    case VSET -> {
                        int n = index(v.imm(), variables, "variable");
                        typed(code, types, v.a(), f.locals().get(n), base);
                        put(code, f.locals().get(n), 2 * (argc + n));
                        continue;
                    }
                    case FNEG, F2I -> {
                        typed(code, types, v.a(), Type.F64, base);
                        if (v.op() == Op.FNEG) {
                            code.dneg();
                            result = Type.F64;
                        } else
                            code.d2l();
                    }
                    case SEXT, ZEXT -> {
                        int width = Math.toIntExact(v.imm());
                        if (width != 1 && width != 2 && width != 4)
                            throw new IllegalArgumentException("Invalid AIR extension width");
                        int shift = 64 - 8 * width;
                        typed(code, types, v.a(), Type.I64, base);
                        if (v.op() == Op.SEXT)
                            code.ldc(shift).lshl().ldc(shift).lshr();
                        else
                            code.ldc((1L << (width * 8)) - 1).land();
                    }
                    case U2F -> {
                        var small = code.newLabel();
                        var done = code.newLabel();
                        typed(code, types, v.a(), Type.I64, base);
                        code.lconst_0().lcmp().ifge(small);
                        typed(code, types, v.a(), Type.I64, base);
                        code.iconst_1().lushr();
                        typed(code, types, v.a(), Type.I64, base);
                        code.lconst_1().land().lor().l2d().dup2().dadd().goto_(done);
                        code.labelBinding(small);
                        typed(code, types, v.a(), Type.I64, base);
                        code.l2d().labelBinding(done);
                        result = Type.F64;
                    }
                    case F2U -> {
                        var zero = code.newLabel();
                        var small = code.newLabel();
                        var done = code.newLabel();
                        typed(code, types, v.a(), Type.F64, base);
                        code.dconst_0().dcmpl().iflt(zero); // includes NaN
                        typed(code, types, v.a(), Type.F64, base);
                        code.ldc(0x1.0p63).dcmpl().iflt(small);
                        typed(code, types, v.a(), Type.F64, base);
                        code.ldc(0x1.0p63).dsub().d2l().ldc(Long.MIN_VALUE).lxor().goto_(done);
                        code.labelBinding(zero).lconst_0().goto_(done);
                        code.labelBinding(small);
                        typed(code, types, v.a(), Type.F64, base);
                        code.d2l().labelBinding(done);
                    }
                    case I2F -> {
                        typed(code, types, v.a(), Type.I64, base);
                        code.l2d();
                        result = Type.F64;
                    }
                    case FADD, FSUB, FMUL, FDIV, FEQ, FNE, FLT, FLE, FGT, FGE -> {
                        typed(code, types, v.a(), Type.F64, base);
                        typed(code, types, v.b(), Type.F64, base);
                        switch (v.op()) {
                            case FADD -> code.dadd();
                            case FSUB -> code.dsub();
                            case FMUL -> code.dmul();
                            case FDIV -> code.ddiv();
                            // Order predicates are false for NaN. Equality is ordered;
                            // inequality is true when unordered (NaN != anything).
                            case FEQ -> {
                                code.dcmpl();
                                flag(code, Op.EQ);
                            }
                            case FNE -> {
                                code.dcmpl();
                                flag(code, Op.NE);
                            }
                            case FLT -> {
                                code.dcmpg();
                                flag(code, Op.SLT);
                            }
                            case FLE -> {
                                code.dcmpg();
                                flag(code, Op.SLE);
                            }
                            case FGT -> {
                                code.dcmpl();
                                flag(code, Op.SGT);
                            }
                            case FGE -> {
                                code.dcmpl();
                                flag(code, Op.SGE);
                            }
                            default -> throw new AssertionError(v.op());
                        }
                        if (v.op() == Op.FADD || v.op() == Op.FSUB || v.op() == Op.FMUL || v.op() == Op.FDIV)
                            result = Type.F64;
                    }
                    case COPY, NEG, BNOT, ZERO -> {
                        if (v.op() == Op.COPY) {
                            result = types[index(v.a(), types.length, "copy")];
                            if (result == null)
                                throw new IllegalArgumentException("AIR copy of unavailable value");
                        }
                        typed(code, types, v.a(), result, base);
                        switch (v.op()) {
                            case NEG -> code.lneg();
                            case BNOT -> code.ldc(-1L).lxor();
                            case ZERO -> {
                                code.lconst_0().lcmp();
                                flag(code, Op.EQ);
                            }
                            default -> {
                            }
                        }
                    }
                    default -> {
                        int a = index(v.a(), types.length, "left operand"),
                            b = index(v.b(), types.length, "right operand");
                        if (types[a] != Type.I64 || types[b] != Type.I64)
                            throw new IllegalArgumentException("Integer AIR operation on invalid operand");
                        binary(code, v.op(), base + 2 * a, base + 2 * b);
                    }
                }
                types[i] = result;
                put(code, result, base + 2 * i);
            }
            switch (block.exit()) {
                case RET -> {
                    typed(code, types, block.value(), f.result(), base);
                    if (frameSize > 0) {
                        put(code, f.result(), resultSlot);
                        code.goto_(cleanup);
                    } else if (f.result() == Type.F64)
                        code.dreturn();
                    else
                        code.lreturn();
                }
                case JUMP -> code.goto_(labels[index(block.target(), labels.length, "jump")]);
                case JZ, JNZ -> {
                    typed(code, types, block.value(), Type.I64, base);
                    code.lconst_0().lcmp();
                    Label dest = labels[index(block.target(), labels.length, "target")];
                    if (block.exit() == Exit.JZ)
                        code.ifeq(dest);
                    else
                        code.ifne(dest);
                    code.goto_(labels[index(block.other(), labels.length, "other target")]);
                }
            }
        }
        code.labelBinding(end);
        Label[] landings = regions.stream().map(r -> code.newLabel()).toArray(Label[] ::new);
        for (int i = 0; i < regions.size(); i++) {
            var r = regions.get(i);
            code.exceptionCatch(labels[r.first()], r.end() == labels.length ? end : labels[r.end()],
                    landings[i], r.type());
        }
        if (frameSize > 0) {
            var leave = MethodTypeDesc.ofDescriptor("(J)V");
            code.labelBinding(cleanup).lload(frameSlot).invokestatic(memory, "leaveFrame", leave);
            get(code, f.result(), resultSlot);
            if (f.result() == Type.F64)
                code.dreturn();
            else
                code.lreturn();
            code.labelBinding(handler)
                    .astore(exceptionSlot)
                    .lload(frameSlot)
                    .invokestatic(memory, "leaveFrame", leave)
                    .aload(exceptionSlot)
                    .athrow();
            code.exceptionCatchAll(begin, cleanup, handler);
        }
        for (int i = 0; i < regions.size(); i++) {
            var r = regions.get(i);
            code.labelBinding(landings[i]).pop().goto_(labels[r.target()]);
        }
    }

    private static int index(long n, int length, String what) {
        if (n < 0 || n >= length)
            throw new IllegalArgumentException("Invalid AIR " + what + ": " + n);
        return (int) n;
    }

    private static void binary(CodeBuilder c, Op op, int a, int b) {
        if (op == Op.SDIV) {
            // AIR's signed word divide traps on the lone overflow pair.
            // JVM ldiv alone wrapped it to MIN_VALUE.
            Label safe = c.newLabel();
            c.lload(a).ldc(Long.MIN_VALUE).lcmp().ifne(safe).lload(b).ldc(-1L).lcmp().ifne(safe);
            var ex = ClassDesc.of("java.lang.ArithmeticException");
            c.new_(ex).dup().invokespecial(ex, "<init>", MethodTypeDesc.ofDescriptor("()V")).athrow();
            c.labelBinding(safe);
        }
        c.lload(a).lload(b);
        var longs = ClassDesc.of("java.lang.Long");
        switch (op) {
            case ADD -> c.ladd();
            case SUB -> c.lsub();
            case MUL -> c.lmul();
            case SDIV -> c.ldiv();
            case SMOD -> c.lrem();
            case UDIV, UMOD ->
                c.invokestatic(longs, op == Op.UDIV ? "divideUnsigned" : "remainderUnsigned",
                        MethodTypeDesc.ofDescriptor("(JJ)J"));
            case ULT, ULE, UGT, UGE -> {
                c.invokestatic(longs, "compareUnsigned", MethodTypeDesc.ofDescriptor("(JJ)I"));
                flag(c, switch (op) {
                    case ULT -> Op.SLT;
                    case ULE -> Op.SLE;
                    case UGT -> Op.SGT;
                    case UGE -> Op.SGE;
                    default -> throw new AssertionError(op);
                });
            }
            case AND -> c.land();
            case OR -> c.lor();
            case XOR -> c.lxor();
            case SHL -> c.l2i().lshl();
            case SHR -> c.l2i().lushr();
            case SAR -> c.l2i().lshr();
            default -> {
                c.lcmp();
                flag(c, op);
            }
        }
    }

    private static void flag(CodeBuilder c, Op op) {
        Label yes = c.newLabel(), done = c.newLabel();
        switch (op) {
            case EQ -> c.ifeq(yes);
            case NE -> c.ifne(yes);
            case SLT -> c.iflt(yes);
            case SLE -> c.ifle(yes);
            case SGT -> c.ifgt(yes);
            case SGE -> c.ifge(yes);
            default -> throw new IllegalArgumentException("Unsupported AIR i64 operation: " + op);
        }
        c.lconst_0().goto_(done).labelBinding(yes).lconst_1().labelBinding(done);
    }
}
