(* Source-mapped semantic obligations for the AIRPL frontend.

   This is a readable, unbounded list/state formalization of the decisions
   repaired in eval.c, air_jit.c and idioms.c. It does not import arbitrary
   production C or claim to verify the compiler, allocation, or native code.
   Integers in the tolerance example represent hundredths; actual binary64
   comparisons are separately tested against the C evaluator.
   Each theorem is closed by Rocq/Coq's kernel without additional axioms. *)
From Coq Require Import Bool.Bool Lists.List Arith.PeanoNat ZArith.ZArith
  Sorting.Sorted Lia.
Import ListNotations.

(* eval.c: apl_eval_ref evaluates the right child first, then the left.
   Abstract observable state is a counter and a list of output events.
   Primitive operations and reads are pure in this model; unknown calls are
   conservatively effectful; error/stack/heap behavior are outside this model.
   apl_probe_safe recursively excludes effectful subtrees, including named
   opaque dfns. Specialized stencil planning requires local assignments only. *)
Inductive expr : Type :=
| Pure : expr
| Assign : nat -> expr
| Print : nat -> expr
| Monad : expr -> expr
| Dyad : expr -> expr -> expr
| OpaqueCall : nat -> expr.

Definition observation := (nat * list nat)%type.
Fixpoint eval (e : expr) (s : nat) : observation :=
  match e with
  | Pure => (s, [])
  | Assign n => (s+n, [])
  | Print n => (s, [n])
  | Monad y => eval y s
  | Dyad x y =>
    let '(s1, tr1) := eval y s in
    let '(s2, tr2) := eval x s1 in (s2, tr1 ++ tr2)
  | OpaqueCall n => (s+n, [n])
  end.

Fixpoint probe_safe (e : expr) : bool :=
  match e with
  | Pure => true
  | Monad y => probe_safe y
  | Dyad x y => probe_safe x && probe_safe y
  | _ => false
  end.

Theorem pure_probe_unobservable : forall e s,
    probe_safe e = true -> eval e s = (s, []).
Proof.
  induction e; intros s H; simpl in H |- *; try discriminate; auto.
  apply andb_true_iff in H as [Hx Hy].
  rewrite (IHe2 s Hy), (IHe1 s Hx); reflexivity.
Qed.

(* air_jit.c: a handled kernel consumes one evaluation; a missed probe can
   replay. Corrected gate examines the AST before speculative evaluation. *)
Definition old_dispatch (handled : bool) (e : expr) (s : nat) : observation :=
  let '(s1,t1) := eval e s in
  if handled then (s1,t1)
  else let '(s2,t2) := eval e s1 in (s2, t1 ++ t2).

Definition fixed_dispatch (handled : bool) (e : expr) (s : nat) : observation :=
  if probe_safe e then old_dispatch handled e s else eval e s.

Theorem effect_safe_dispatch : forall h e s,
    fixed_dispatch h e s = eval e s.
Proof.
  intros h e s; unfold fixed_dispatch.
  destruct (probe_safe e) eqn:H; [|reflexivity].
  unfold old_dispatch; rewrite (pure_probe_unobservable e s H).
  destruct h; rewrite ?(pure_probe_unobservable e s H); reflexivity.
Qed.

Theorem right_before_left_trace : forall x y s s1 s2 t1 t2,
    eval y s = (s1,t1) -> eval x s1 = (s2,t2) ->
    eval (Dyad x y) s = (s2,t1++t2).
Proof. intros; simpl; now rewrite H,H0. Qed.

Example old_replays_assignment :
  old_dispatch false (Monad (Assign 1)) 0 = (2,[]).
Proof. reflexivity. Qed.
Example corrected_assignment_once :
  fixed_dispatch false (Monad (Assign 1)) 0 = (1,[]).
Proof. reflexivity. Qed.
Example fixed_right_to_left_quad :
  fixed_dispatch false (Dyad (Monad (Print 11)) (Monad (Print 22))) 0
  = (0,[22;11]).
Proof. reflexivity. Qed.

(* eval.c: dyadic selectors return the selected input descriptor zero-copy,
   not the whole pointwise DAG domain. A shape is an arbitrary list of
   nonnegative extents; length = rank; count = product.
   air_jit.c: old global-domain selection preferred the right nonsingleton,
   then the left. The repaired dag_apply_dyad rejects the selector, so
   normal application retains the exact chosen descriptor and rank. *)
Definition shape := list nat.
Fixpoint count (s : shape) : nat :=
  match s with [] => 1 | n::rest => n * count rest end.
Inductive selector := Left | Right.
Definition select_shape (side : selector) (x y : shape) : shape :=
  match side with Left => x | Right => y end.
Definition old_selector_domain (x y : shape) : shape :=
  if 1 <? count y then y else x.
Definition jit_selector_shape (_ : selector) (_ _ : shape) : option shape := None.
Definition dispatch_selector (side : selector) (x y : shape) :=
  match jit_selector_shape side x y with
  | Some s => s
  | None => select_shape side x y
  end.

Example old_selector_rank_counterexample :
  old_selector_domain [256] [] <> select_shape Right [256] [].
Proof. discriminate. Qed.
Theorem selector_preserves_descriptor : forall side x y,
  dispatch_selector side x y = select_shape side x y.
Proof. intros; reflexivity. Qed.
Corollary selector_preserves_rank : forall side x y,
  length (dispatch_selector side x y) = length (select_shape side x y).
Proof. intros; rewrite selector_preserves_descriptor; reflexivity. Qed.
Corollary selector_preserves_count : forall side x y,
  count (dispatch_selector side x y) = count (select_shape side x y).
Proof. intros; rewrite selector_preserves_descriptor; reflexivity. Qed.

(* eval.c: parse_rank_spec accepts scalar or vector of 1..3 elements.
   air_jit.c: both specialized row paths now additionally test rank<=1.
   Only admission by shape/count is modeled; numeric rank semantics are not. *)
Definition rank_spec_valid (rank n : nat) : bool :=
  (rank <=? 1) && ((1 <=? n) && (n <=? 3)).
Definition old_monad_rank_match (n : nat) (v : Z) :=
  (n =? 1) && Z.eqb v 1.
Definition fixed_monad_rank_match (rank n : nat) (v : Z) :=
  (rank <=? 1) && old_monad_rank_match n v.
Definition old_dyad_rank_match (n : nat) (l r : Z) :=
  ((n =? 2) || (n =? 3)) &&
  ((Z.eqb l 0 && Z.eqb r 1) || (Z.eqb l 1 && Z.eqb r 0)).
Definition fixed_dyad_rank_match (rank n : nat) (l r : Z) :=
  (rank <=? 1) && old_dyad_rank_match n l r.
Example old_rank_accepts_rank2 :
  old_monad_rank_match 1 1 = true /\ rank_spec_valid 2 1 = false.
Proof. split; reflexivity. Qed.
Theorem monad_rank_guard_sound : forall rank n v,
  fixed_monad_rank_match rank n v = true -> rank_spec_valid rank n = true.
Proof.
  intros rank n v H; unfold fixed_monad_rank_match, old_monad_rank_match in H.
  apply andb_true_iff in H as [Hr H].
  apply andb_true_iff in H as [Hn _].
  apply Nat.eqb_eq in Hn; subst n; unfold rank_spec_valid; now rewrite Hr.
Qed.
Theorem dyad_rank_guard_sound : forall rank n l r,
  fixed_dyad_rank_match rank n l r = true -> rank_spec_valid rank n = true.
Proof.
  intros rank n l r H; unfold fixed_dyad_rank_match, old_dyad_rank_match in H.
  apply andb_true_iff in H as [Hr H].
  apply andb_true_iff in H as [Hn _].
  apply orb_true_iff in Hn; destruct Hn as [H2|H3];
    apply Nat.eqb_eq in H2 || apply Nat.eqb_eq in H3;
    subst n; unfold rank_spec_valid; now rewrite Hr.
Qed.

(* idioms.c: tolerant nub now checks *all preceding original inputs*.
   No symmetry or transitivity is assumed about the equality boolean.
   Reference index-of checks the original array from the start; on the
   self-index mask x is kept iff no preceding input compares equal to x.
   The C loops enumerate original inputs; reversed-prefix representation
   below is an equivalent list model, not an array lifetime proof. *)
Section Nub.
  Context {A : Type}.
  Variable eq : A -> A -> bool.
  Fixpoint nub_reference (prefix xs : list A) : list A :=
    match xs with
    | [] => []
    | x::rest =>
      let tail := nub_reference (prefix ++ [x]) rest in
      if existsb (fun y => eq y x) prefix then tail else x::tail
    end.
  Fixpoint nub_fixed (seen xs : list A) : list A :=
    match xs with
    | [] => []
    | x::rest =>
      let tail := nub_fixed (x::seen) rest in
      if existsb (fun y => eq y x) seen then tail else x::tail
    end.
  Fixpoint nub_old (kept xs : list A) : list A :=
    match xs with
    | [] => []
    | x::rest =>
      if existsb (eq x) kept then nub_old kept rest
      else x::nub_old (x::kept) rest
    end.
  Lemma existsb_rev_eq : forall (p : A -> bool) xs,
    existsb p (rev xs) = existsb p xs.
  Proof.
    intros p xs; induction xs; simpl; [reflexivity|].
    rewrite existsb_app, IHxs; simpl.
    destruct (p a), (existsb p xs); reflexivity.
  Qed.
  Theorem nub_correct_prefix : forall xs seen,
    nub_fixed seen xs = nub_reference (rev seen) xs.
  Proof.
    induction xs as [|x xs IH]; intros seen; simpl; [reflexivity|].
    rewrite IH, existsb_rev_eq; reflexivity.
  Qed.
  Corollary nub_correct_all_lengths : forall xs,
    nub_fixed [] xs = nub_reference [] xs.
  Proof. intro xs; apply nub_correct_prefix. Qed.
End Nub.

(* Relative tolerance 0.1 over positive integer hundredths. *)
Definition tol10 (x y : Z) : bool :=
  Z.leb (10 * Z.abs (x-y)) (Z.max (Z.abs x) (Z.abs y)).
Example nontransitive_tolerance :
  tol10 100 108 = true /\ tol10 108 116 = true /\ tol10 100 116 = false.
Proof. vm_compute; auto. Qed.
Example old_nub_counterexample :
  nub_old tol10 [] [100;108;116]%Z = [100;116]%Z.
Proof. reflexivity. Qed.
Example fixed_nub_same_as_index_of :
  nub_fixed tol10 [] [100;108;116]%Z = [100]%Z.
Proof. reflexivity. Qed.

(* Sorted metadata: compare adjacent values using tolerant predicate to
   answer user's query, but flag exact ordering only if each exact
   comparison holds. Grade/sort/argext require exact ordering. Model F64
   over Z values with an arbitrary tolerant order predicate; actual C
   ordered comparisons include IEEE unordered rejection. *)
Fixpoint adjacent_from (p : Z -> Z -> bool) (prev : Z)
  (tail : list Z) : bool :=
  match tail with
  | [] => true
  | x::rest => p prev x && adjacent_from p x rest
  end.
Definition adjacent (p : Z -> Z -> bool) (xs : list Z) : bool :=
  match xs with [] => true | x::rest => adjacent_from p x rest end.
Definition tolerant_le (x y : Z) := Z.leb x y || tol10 x y.
Definition old_asc_flag (xs : list Z) := adjacent tolerant_le xs.
Definition fixed_asc_flag (xs : list Z) :=
  adjacent tolerant_le xs && adjacent Z.leb xs.
Example old_asc_counterexample :
  old_asc_flag [108;100]%Z = true /\ adjacent Z.leb [108;100]%Z = false.
Proof. split; reflexivity. Qed.
Definition tolerant_ge (x y : Z) := tolerant_le y x.
Definition exact_ge (x y : Z) := Z.leb y x.
Definition fixed_dsc_flag (xs : list Z) :=
  adjacent tolerant_ge xs && adjacent exact_ge xs.

(* General relation: the adjacent comparisons establish Sorted, while
   transitivity of the exact <= or >= relation can supply global pair order.
   Unlike tolerant ordering, both exact directions are transitive. *)
Lemma adjacent_sorted : forall (p : Z -> Z -> bool) (R : Z -> Z -> Prop),
  (forall x y, p x y = true -> R x y) ->
  forall xs, adjacent p xs = true -> Sorted R xs.
Proof.
  intros p R Hp. induction xs as [|x tail IH]; intro H; [constructor|].
  destruct tail as [|y ys]; [constructor; constructor|].
  simpl in H. apply andb_true_iff in H as [Hxy Htail].
  constructor.
  - apply IH. exact Htail.
  - constructor. now apply Hp.
Qed.
Theorem exact_asc_flag_sound : forall xs,
  fixed_asc_flag xs = true -> Sorted Z.le xs.
Proof.
  intros xs H. unfold fixed_asc_flag in H.
  apply andb_true_iff in H as [_ H].
  apply (adjacent_sorted Z.leb Z.le); [intros x y Hxy; now apply Z.leb_le in Hxy|exact H].
Qed.
Theorem exact_dsc_flag_sound : forall xs,
  fixed_dsc_flag xs = true -> Sorted (fun x y => (y <= x)%Z) xs.
Proof.
  intros xs H. unfold fixed_dsc_flag in H.
  apply andb_true_iff in H as [_ H].
  apply (adjacent_sorted exact_ge (fun x y => (y <= x)%Z));
    [intros x y Hxy; unfold exact_ge in Hxy; now apply Z.leb_le in Hxy|exact H].
Qed.

(* Related run-mask/start idiom: adjacency compares each element with its
   immediate predecessor, not the last *different* value. *)
Section Runs.
  Variable eq : Z -> Z -> bool.
  Fixpoint run_fixed (prev : Z) (tail : list Z) : list bool :=
    match tail with
    | [] => []
    | x::rest => negb (eq x prev) :: run_fixed x rest
    end.
  Fixpoint run_old (prev : Z) (tail : list Z) : list bool :=
    match tail with
    | [] => []
    | x::rest =>
      if eq x prev then false :: run_old prev rest
      else true :: run_old x rest
    end.
  Definition pair_mask (xs : list Z) :=
    map (fun '(x,y) => negb (eq y x)) (combine xs (tl xs)).
  Theorem corrected_adjacent_mask : forall prev tail,
    run_fixed prev tail = pair_mask (prev::tail).
  Proof.
    intros prev tail; revert prev.
    induction tail as [|x xs IH]; intro prev; [reflexivity|].
    unfold pair_mask in *; simpl. f_equal.
    apply (IH x).
  Qed.
End Runs.
Example old_run_mask_wrong :
 run_old tol10 100 [108;116]%Z = [false;true].
Proof. reflexivity. Qed.
Example fixed_run_mask :
 run_fixed tol10 100 [108;116]%Z = [false;false].
Proof. reflexivity. Qed.

Print Assumptions pure_probe_unobservable.
Print Assumptions effect_safe_dispatch.
Print Assumptions right_before_left_trace.
Print Assumptions selector_preserves_descriptor.
Print Assumptions selector_preserves_rank.
Print Assumptions selector_preserves_count.
Print Assumptions monad_rank_guard_sound.
Print Assumptions dyad_rank_guard_sound.
Print Assumptions nub_correct_all_lengths.
Print Assumptions exact_asc_flag_sound.
Print Assumptions exact_dsc_flag_sound.
Print Assumptions corrected_adjacent_mask.
