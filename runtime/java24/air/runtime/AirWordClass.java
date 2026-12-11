package air.runtime;

import java.lang.classfile.ClassFile;
import java.lang.classfile.CodeBuilder;
import java.lang.classfile.Label;
import java.lang.constant.ClassDesc;
import java.lang.constant.DynamicConstantDesc;
import static java.lang.constant.ConstantDescs.BSM_CLASS_DATA_AT;
import static java.lang.constant.ConstantDescs.CD_MethodHandle;
import java.lang.constant.MethodTypeDesc;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;

import static java.lang.classfile.ClassFile.ACC_PUBLIC;
import static java.lang.classfile.ClassFile.ACC_STATIC;
import static java.lang.constant.ConstantDescs.CD_long;

/**
 * JVM-resident emitter for the scalar i64 subset of AIR. SSA value numbers
 * are local to each block; mutable virtual variables connect blocks. This
 * interface takes checked AIR operations, never frontend tokens or syntax.
 */
public final class AirWordClass {
    public enum Op {
        ARG, IMM, COPY, VGET, VSET, ZERO, NEG, BNOT,
        ADD, SUB, MUL, SDIV, SMOD, AND, OR, XOR, SHL, SHR, SAR,
        EQ, NE, SLT, SLE, SGT, SGE, CALL, LOAD, STORE
    }
    public enum Exit { RET, JUMP, JZ, JNZ }
    public record Value(Op op, int a, int b, long imm) {}
    public record Block(List<Value> code, Exit exit, int value, int target, int other) {
        public Block { code=List.copyOf(code); }
    }

    /** Targets a method by module index; arguments are block-local AIR SSA ids. */
    public record Call(int target, List<Integer> args) {
        public Call { args=List.copyOf(args); }
    }
    public record Function(String name, int argc, int variables, List<Block> blocks, List<Call> calls) {
        public Function { blocks=List.copyOf(blocks); calls=List.copyOf(calls); }
    }

    private AirWordClass() {}

    public static byte[] emit(String className, String method, int argc, int variables, List<Block> blocks) {
        return emitModule(className,List.of(new Function(method,argc,variables,blocks,List.of())));
    }

    /** Emits one module, resolving calls strictly to the supplied method table. */
    public static byte[] emitModule(String className, List<Function> input) {
        return emitModule(className,input,null);
    }

    /** Optional embedding-defined static load(long,int):long and store(long,long,int):void.
     * Format: low nibble = width in bytes, bit 4 = sign extension on load.
     * Without this binding, any memory operation is rejected at emission. */
    public static byte[] emitModule(String className, List<Function> input, ClassDesc memory) {
        if(!identifier(className)) throw new IllegalArgumentException("Invalid bounded JVM AIR class name");
        return emitModule(ClassDesc.of(className),input,memory,List.of());
    }

    /** Imported function slots have a signature and no body. A call to one uses
     * the corresponding exact MethodHandle in the hidden class's class-data list;
     * no Java reflection, symbol lookup or native address in the emitted method. */
    public static byte[] emitModule(ClassDesc owner,List<Function> input,ClassDesc memory,List<Integer> boundSlots) {
        if(!owner.isClassOrInterface()) throw new IllegalArgumentException("Invalid bounded JVM AIR class");
        var functions=List.copyOf(input);
        if(functions.isEmpty() || functions.size()>4096)
            throw new IllegalArgumentException("Invalid bounded JVM AIR module");
        var names=new HashSet<String>();
        int[] imports=new int[functions.size()];
        Arrays.fill(imports,-1);
        for(int i=0;i<boundSlots.size();i++) {
            int k=index(boundSlots.get(i),functions.size(),"import slot");
            if(imports[k]!=-1) throw new IllegalArgumentException("Duplicate AIR import slot");
            imports[k]=i;
        }
        for(int i=0;i<functions.size();i++) {
            Function f=functions.get(i);
            boolean imported=imports[i]>=0;
            if(!identifier(f.name()) || !names.add(f.name()) || f.argc()<0 || f.argc()>127 ||
               f.variables()<0 || f.variables()>4096 || f.blocks().isEmpty()!=imported || f.blocks().size()>4096 ||
               (imported && (!f.calls().isEmpty() || f.variables()!=0)))
                throw new IllegalArgumentException("Invalid bounded JVM AIR method: "+f.name());
        }
        return ClassFile.of().build(owner,cb -> {
            for(int i=0;i<functions.size();i++) if(imports[i]<0) {
                Function f=functions.get(i);
                cb.withMethodBody(f.name(),descriptor(f.argc()),ACC_PUBLIC|ACC_STATIC,
                    code->body(code,f,owner,functions,memory,imports));
            }
        });
    }

    private static boolean identifier(String name) {
        return name.matches("[A-Za-z_$][A-Za-z0-9_$]*");
    }

    private static MethodTypeDesc descriptor(int argc) {
        ClassDesc[] args=new ClassDesc[argc];
        Arrays.fill(args,CD_long);
        return MethodTypeDesc.of(CD_long,args);
    }

    private static void body(CodeBuilder code, Function f, ClassDesc owner, List<Function> functions, ClassDesc memory, int[] imports) {
        int argc=f.argc(), variables=f.variables();
        List<Block> blocks=f.blocks();
        Label[] labels=blocks.stream().map(block->code.newLabel()).toArray(Label[]::new);
        int base=2*(argc+variables);
        for(int i=0;i<variables;i++) code.lconst_0().lstore(2*(argc+i));
        for(int k=0;k<blocks.size();k++) {
            Block block=blocks.get(k);
            int size=block.code().size();
            if(size>4096) throw new IllegalArgumentException("Invalid JVM AIR block size");
            code.labelBinding(labels[k]);
            int[] slots=new int[size];
            Arrays.fill(slots,-1);
            for(int i=0;i<size;i++) {
                Value v=block.code().get(i);
                switch(v.op()) {
                case ARG -> code.lload(2*index(v.imm(),argc,"argument"));
                case IMM -> code.ldc(v.imm());
                case VGET -> code.lload(2*(argc+index(v.imm(),variables,"variable")));
                case CALL -> {
                    Call call=f.calls().get(index(v.imm(),f.calls().size(),"call"));
                    Function callee=functions.get(index(call.target(),functions.size(),"callee"));
                    if(call.args().size()!=callee.argc())
                        throw new IllegalArgumentException("Wrong AIR call arity for "+callee.name());
                    int bound=imports[call.target()];
                    if(bound>=0) code.ldc(DynamicConstantDesc.ofNamed(BSM_CLASS_DATA_AT,"_",CD_MethodHandle,bound));
                    for(int arg:call.args()) code.lload(slot(slots,arg));
                    if(bound>=0) code.invokevirtual(CD_MethodHandle,"invokeExact",descriptor(callee.argc()));
                    else code.invokestatic(owner,callee.name(),descriptor(callee.argc()));
                }
                case LOAD, STORE -> {
                    int mode=Math.toIntExact(v.imm());
                    int width=mode & 15;
                    if(memory==null || (width!=1 && width!=2 && width!=4 && width!=8) ||
                       (mode & ~(v.op()==Op.LOAD ? 31 : 15))!=0)
                        throw new IllegalArgumentException("Invalid or unbound AIR memory operation");
                    code.lload(slot(slots,v.a()));
                    if(v.op()==Op.STORE) {
                        code.lload(slot(slots,v.b())).ldc(mode)
                            .invokestatic(memory,"store",MethodTypeDesc.ofDescriptor("(JJI)V"));
                        continue;
                    }
                    code.ldc(mode).invokestatic(memory,"load",MethodTypeDesc.ofDescriptor("(JI)J"));
                }
                case VSET -> {
                    code.lload(slot(slots,v.a())).lstore(2*(argc+index(v.imm(),variables,"variable")));
                    continue;
                }
                case COPY, NEG, BNOT, ZERO -> {
                    code.lload(slot(slots,v.a()));
                    switch(v.op()) {
                    case NEG -> code.lneg();
                    case BNOT -> code.ldc(-1L).lxor();
                    case ZERO -> {
                        code.lconst_0().lcmp();
                        flag(code,Op.EQ);
                    }
                    default -> {}
                    }
                }
                default -> binary(code,v.op(),slot(slots,v.a()),slot(slots,v.b()));
                }
                slots[i]=base+2*i;
                code.lstore(slots[i]);
            }
            switch(block.exit()) {
            case RET -> code.lload(slot(slots,block.value())).lreturn();
            case JUMP -> code.goto_(labels[index(block.target(),labels.length,"jump")]);
            case JZ, JNZ -> {
                code.lload(slot(slots,block.value())).lconst_0().lcmp();
                Label dest=labels[index(block.target(),labels.length,"target")];
                if(block.exit()==Exit.JZ) code.ifeq(dest);
                else code.ifne(dest);
                code.goto_(labels[index(block.other(),labels.length,"other target")]);
            }
            }
        }
    }

    private static int index(long n,int length,String what) {
        if(n<0 || n>=length) throw new IllegalArgumentException("Invalid AIR "+what+": "+n);
        return (int)n;
    }
    private static int slot(int[] slots,int n) {
        int result=slots[index(n,slots.length,"operand")];
        if(result<0) throw new IllegalArgumentException("AIR operand is not a prior value of this block: "+n);
        return result;
    }

    private static void binary(CodeBuilder c,Op op,int a,int b) {
        if(op==Op.SDIV) {
            // AIR's signed word divide traps on the lone overflow pair.
            // JVM ldiv alone wrapped it to MIN_VALUE.
            Label safe=c.newLabel();
            c.lload(a).ldc(Long.MIN_VALUE).lcmp().ifne(safe)
             .lload(b).ldc(-1L).lcmp().ifne(safe);
            var ex=ClassDesc.of("java.lang.ArithmeticException");
            c.new_(ex).dup().invokespecial(ex,"<init>",MethodTypeDesc.ofDescriptor("()V")).athrow();
            c.labelBinding(safe);
        }
        c.lload(a).lload(b);
        switch(op) {
        case ADD -> c.ladd();
        case SUB -> c.lsub();
        case MUL -> c.lmul();
        case SDIV -> c.ldiv();
        case SMOD -> c.lrem();
        case AND -> c.land();
        case OR -> c.lor();
        case XOR -> c.lxor();
        case SHL -> c.l2i().lshl();
        case SHR -> c.l2i().lushr();
        case SAR -> c.l2i().lshr();
        default -> { c.lcmp(); flag(c,op); }
        }
    }

    private static void flag(CodeBuilder c,Op op) {
        Label yes=c.newLabel(),done=c.newLabel();
        switch(op) {
        case EQ -> c.ifeq(yes);
        case NE -> c.ifne(yes);
        case SLT -> c.iflt(yes);
        case SLE -> c.ifle(yes);
        case SGT -> c.ifgt(yes);
        case SGE -> c.ifge(yes);
        default -> throw new IllegalArgumentException("Unsupported AIR i64 operation: "+op);
        }
        c.lconst_0().goto_(done).labelBinding(yes).lconst_1().labelBinding(done);
    }
}
