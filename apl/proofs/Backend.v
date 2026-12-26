(* Human-readable proof obligations for AIRPL's fused numeric backend.
   Base b8c0b483; source landmarks are names, not fragile line numbers.

   This is a mathematical model of loop/index and guard decisions in
   apl/air_jit.c, array.c, apl_dsl.h. It does NOT prove arbitrary C,
   allocator lifetimes, SIMD instruction selection or an IEEE-754 library.
   Binary64 rounding closure and correctness of leaf metadata are explicit
   boundary assumptions; concrete IEEE witnesses are separately executed. *)
From Coq Require Import ZArith.ZArith Lia Lists.List Bool.Bool QArith.QArith QArith.Qabs QArith.Qpower Lra.
Import ListNotations.
Open Scope Z_scope.

(* air_jit.c run_jit_map/run_jit_reduce: n2=n & -2*VL; n1=n & -VL.
   Z.land models the infinite sign extension of the two's-complement mask.
   The allocation proves that n fits unsigned 64 bits, so its low 64 bits
   and this nonnegative masked result agree.
   The lane widths for 8-byte SSE/AVX/NEON/scalar are 1,2,4,8. *)
Definition down (n v : Z) := n - n mod v.

Theorem bit_mask_round_down n k :
  0 <= k -> Z.land n (-(2^k)) = down n (2^k).
Proof.
  intros Hk. unfold down.
  assert (M: Z.lnot (Z.ones k) = -(2^k)).
  { rewrite Z.ones_equiv. unfold Z.pred. apply Z.lnot_pred. }
  rewrite <- M, <- Z.sub_land_same_l, Z.land_ones by exact Hk.
  reflexivity.
Qed.

(* Direct Euclidean decomposition, avoiding dependence on mask algebra
   in the partition argument. *)
Theorem pair_single_tail n v :
  0 <= n -> 0 < v ->
  let p := down n (2*v) in let q := down n v in
  0 <= p <= q /\ q <= n /\ (q=p \/ q=p+v) /\ 0 <= n-q < v.
Proof.
  intros Hn Hv. unfold down.
  pose proof (Z.mod_pos_bound n (2*v) ltac:(lia)) as Hr.
  pose proof (Z.mod_pos_bound n v Hv) as Hs.
  pose proof (Z.div_mod n (2*v) ltac:(lia)) as Hdiv.
  assert (Hp: 0 <= n - n mod (2*v)).
  { pose proof (Z.div_pos n (2*v) Hn ltac:(lia)). nia. }
  destruct (Z_lt_ge_dec (n mod (2*v)) v) as [Hlt|Hge].
  - assert (E: n mod v = n mod (2*v)).
    { symmetry. apply Z.mod_unique with (q := 2*(n/(2*v))); [left; lia|nia]. }
    rewrite E. lia.
  - assert (E: n mod v = n mod (2*v) - v).
    { symmetry. apply Z.mod_unique with (q := 2*(n/(2*v))+1); [left; lia|nia]. }
    rewrite E. lia.
Qed.

(* Loop-head invariant: i is a multiple of the chunk width and limit too.
   For each lane k in an admitted pair/single/tail iteration, successive
   intervals are contiguous and the last byte lies inside the allocated
   8-byte element region. n <= 2 GiB/8 from array.c apl_alloc. *)
Theorem aligned_chunk_in_bounds n limit i step qi ql k :
  0 <= n <= 268435456 -> 0 < step ->
  i = qi*step -> limit = ql*step ->
  0 <= i < limit -> limit <= n -> 0 <= k < step ->
  i < i+step <= limit /\ i <= i+k < i+step /\
  0 <= 8*(i+k)+7 < 8*n /\ i+step < 2^64.
Proof.
  intros. assert (qi < ql) by nia.
  assert (i+step <= limit) by nia.
  repeat split; lia.
Qed.

(* array.c apl_alloc: checked multiplication for each nonzero dimension.
   Empty arrays are not passed to this JIT map. Rank is bounded to 8, but
   the induction step is valid for any rank. *)
Theorem checked_count_step p dim :
  0 <= p -> 0 < dim -> p <= (2^64-1)/dim ->
  0 <= p*dim <= 2^64-1.
Proof.
  intros Hp Hd Hq.
  pose proof (Z.div_mod (2^64-1) dim ltac:(lia)).
  pose proof (Z.mod_pos_bound (2^64-1) dim Hd). nia.
Qed.

Theorem dense_prefix_step p dim prefix digit sz :
  1 <= p -> 1 <= dim -> 1 <= sz -> p*dim*sz <= 2147483648 ->
  0 <= prefix < p -> 0 <= digit < dim ->
  0 <= prefix*dim+digit < p*dim /\
  0 <= (prefix*dim+digit)*sz /\ (prefix*dim+digit)*sz+sz <= p*dim*sz.
Proof. intros. assert (0 <= prefix*dim+digit < p*dim) by nia. nia. Qed.

(* apl_linear_to_offset/prepare_leaf_args/ab_emit_dag. A live rank-one
   owner must cover both endpoints (including element width); reversing
   changes origin and sign of stride. This conditional proof does not
   establish the invariant for all view constructors or alias lifetimes. *)
Theorem rank1_reverse_in_bounds n stride origin bytes sz i :
  1 <= n -> 1 <= sz <= bytes -> bytes <= 2147483648 ->
  0 <= origin -> origin+sz <= bytes ->
  0 <= origin+(n-1)*stride -> origin+(n-1)*stride+sz <= bytes ->
  0 <= i < n ->
  0 <= origin+i*stride /\ origin+i*stride+sz <= bytes /\
  0 <= origin+(n-1)*stride-i*stride /\
  origin+(n-1)*stride-i*stride+sz <= bytes.
Proof. intros. destruct (Z_le_gt_dec 0 stride); nia. Qed.

(* apl_dsl.h apl_interval_{add,sub,mul}: checked C endpoints interpreted
   as exact signed integers. A successful checked operation is assumed
   to report the mathematical result. *)
Definition fits_i64 (x : Z) := -9223372036854775808 <= x <= 9223372036854775807.

Theorem checked_add_interval xl xh yl yh x y :
  xl <= x <= xh -> yl <= y <= yh ->
  fits_i64 (xl+yl) -> fits_i64 (xh+yh) ->
  fits_i64 (x+y).
Proof. unfold fits_i64. lia. Qed.

Theorem checked_sub_interval xl xh yl yh x y :
  xl <= x <= xh -> yl <= y <= yh ->
  fits_i64 (xl-yh) -> fits_i64 (xh-yl) ->
  fits_i64 (x-y).
Proof. unfold fits_i64. lia. Qed.

Theorem checked_mul_interval xl xh yl yh x y :
  xl <= x <= xh -> yl <= y <= yh ->
  fits_i64 (xl*yl) -> fits_i64 (xl*yh) ->
  fits_i64 (xh*yl) -> fits_i64 (xh*yh) ->
  fits_i64 (x*y).
Proof.
  unfold fits_i64. intros.
  assert (fits_l: -9223372036854775808 <= xl*y <= 9223372036854775807)
    by (destruct (Z_le_gt_dec 0 xl); nia).
  assert (fits_h: -9223372036854775808 <= xh*y <= 9223372036854775807)
    by (destruct (Z_le_gt_dec 0 xh); nia).
  destruct (Z_le_gt_dec 0 y); nia.
Qed.

(* i64_magnitude: the old C expression -hi was undefined at INT64_MIN.
   Negating (v+1) fits signed i64; the final +1 is unsigned and <= 2^63. *)
Definition mag64 (v:Z) := if v <? 0 then -(v+1)+1 else v.
Theorem magnitude_safe v :
  fits_i64 v -> mag64 v = Z.abs v /\ 0 <= mag64 v <= 9223372036854775808 /\
  (v < 0 -> fits_i64 (-(v+1))).
Proof.
  unfold fits_i64, mag64. intros.
  destruct (v <? 0) eqn:E.
  - apply Z.ltb_lt in E. rewrite Z.abs_neq by lia. lia.
  - apply Z.ltb_ge in E. rewrite Z.abs_eq by lia. lia.
Qed.
Example old_upper_endpoint_negation_not_i64 :
  ~ fits_i64 (-(-9223372036854775808)).
Proof. unfold fits_i64. lia. Qed.

(* prove_reduce_i64_safe uses count <= INT64_MAX/m. If the bound
   holds for each term, every prefix (or right-fold subtraction)
   bounded by k*m fits signed i64 too. *)
Theorem reduce_partial_bound k count m acc x :
  0 <= k < count -> 0 <= m ->
  count*m <= 9223372036854775807 ->
  Z.abs acc <= k*m -> Z.abs x <= m ->
  fits_i64 (acc+x) /\ fits_i64 (x-acc).
Proof.
  intros.
  pose proof (Z.abs_triangle acc x).
  pose proof (Z.abs_triangle x (-acc)).
  rewrite Z.abs_opp in H5.
  unfold fits_i64.
  pose proof (Z.abs_le (acc+x) ((k+1)*m)).
  pose proof (Z.abs_le (x-acc) ((k+1)*m)).
  nia.
Qed.

(* New dag_needs_finite_proof/dag_finiteness_guard:
   MayException is the abstract property of a producer that can overflow,
   divide by zero, take an invalid sqrt, or propagate such a value.
   A sink (min/max, comparison, division, compress discard, reduction
   min/max, etc.) is allowed only if it cannot hide one OR the bound
   analysis succeeds. The model abstracts the DAG to a tree of dependencies;
   sharing does not change these Boolean transfer functions. *)
Inductive producer :=
| Leaf
| Unary (creates masks:bool) (x:producer)
| Binary (creates masks:bool) (x y:producer).

Fixpoint risky (e:producer) : bool :=
  match e with
  | Leaf => false
  | Unary c _ x => c || risky x
  | Binary c _ x y => c || risky x || risky y
  end.
Fixpoint needs_proof (e:producer) : bool :=
  match e with
  | Leaf => false
  | Unary _ m x => needs_proof x || (m && risky x)
  | Binary _ m x y => needs_proof x || needs_proof y || (m && (risky x || risky y))
  end.
Definition guarded (fast external_mask proof_ok:bool) (e:producer) :=
  fast || negb (needs_proof e || (external_mask && risky e)) || proof_ok.

Theorem checked_no_unproved_hidden_exception e external_mask :
  guarded false external_mask false e = true ->
  needs_proof e = false /\ (external_mask && risky e)%bool = false.
Proof.
  unfold guarded. simpl.
  rewrite Bool.orb_false_r.
  destruct (needs_proof e), (external_mask && risky e)%bool; simpl; intuition congruence.
Qed.
Definition mul_node := Binary true false Leaf Leaf.
Definition overflow_compare := Binary false true Leaf mul_node.
Example old_div_only_guard_misses_multiply :
  guarded false false false overflow_compare = false.
Proof. reflexivity. Qed.
Example filter_cannot_discard_unproved_overflow :
  guarded false true false mul_node = false.
Proof. reflexivity. Qed.
Example ordinary_root_multiply_still_admitted :
  guarded false false false mul_node = true.
Proof. reflexivity. Qed.

(* Magnitude proof in dag_proves_finite: conservative bounds for exact
   arithmetic. Binary64's round-to-nearest/even preserves any bound
   2^e for e<=1023 because that boundary is representable. We do not
   import or reimplement the IEEE rounding kernel here; this is the
   explicit interface property supplied by that model/implementation.

   Integer magnitudes also model scaled dyadic rationals; the following
   positive-valued bounds use exact arithmetic, not host FP. *)
Theorem add_magnitude_bound x y a b :
  0 <= a -> 0 <= b -> -a <= x <= a -> -b <= y <= b ->
  Z.abs (x+y) <= a+b /\ Z.abs (x-y) <= a+b.
Proof.
  intros. rewrite !Z.abs_le. lia.
Qed.
Theorem mul_magnitude_bound x y a b :
  0 <= a -> 0 <= b -> -a <= x <= a -> -b <= y <= b ->
  Z.abs (x*y) <= a*b.
Proof.
  intros. rewrite Z.abs_mul. apply Z.mul_le_mono_nonneg;
    try apply Z.abs_nonneg; apply Z.abs_le; assumption.
Qed.

(* Exact rational (including dyadic) refinement of the exponent arithmetic.
   Rounding is an input function with a local, stated representability
   contract. The theorems below show the selected exponent is sufficient
   to apply that contract, rather than assuming our entire JIT correct. *)
Local Open Scope Q_scope.
Definition rounded_within (round : Q -> option Q) : Prop :=
  forall e z, (0 <= e <= 1023)%Z -> Qabs z <= 2^e ->
  exists r, round z = Some r /\ Qabs r <= 2^e.

Theorem guarded_fp_add round x y ea eb :
  rounded_within round -> (0 <= ea)%Z -> (0 <= eb)%Z ->
  Qabs x <= 2^ea -> Qabs y <= 2^eb ->
  (Z.max ea eb + 1 <= 1023)%Z ->
  exists r, round (x+y) = Some r /\ Qabs r <= 2^(Z.max ea eb + 1).
Proof.
  intros Hr Ha Hb Hx Hy Hsafe.
  apply Hr; [lia|].
  pose proof (Qpower_le_compat_l 2 ea (Z.max ea eb) (Z.le_max_l ea eb) ltac:(vm_compute; discriminate)).
  pose proof (Qpower_le_compat_l 2 eb (Z.max ea eb) (Z.le_max_r ea eb) ltac:(vm_compute; discriminate)).
  pose proof (Qabs_triangle x y).
  rewrite Qpower_plus by discriminate.
  change (Qabs (x+y) <= 2^(Z.max ea eb) * 2).
  setoid_replace (2^(Z.max ea eb) * 2) with
    (2^(Z.max ea eb) + 2^(Z.max ea eb)) by ring.
  eapply Qle_trans; [apply Qabs_triangle|].
  apply Qplus_le_compat; eapply Qle_trans; eassumption.
Qed.

Theorem guarded_fp_mul round x y ea eb :
  rounded_within round -> (0 <= ea)%Z -> (0 <= eb)%Z ->
  Qabs x <= 2^ea -> Qabs y <= 2^eb ->
  (ea+eb <= 1023)%Z ->
  exists r, round (x*y) = Some r /\ Qabs r <= 2^(ea+eb).
Proof.
  intros Hr Ha Hb Hx Hy Hsafe.
  apply Hr; [lia|].
  rewrite Qabs_Qmult, Qpower_plus by discriminate.
  pose proof (Qabs_nonneg x).
  pose proof (Qabs_nonneg y).
  pose proof (Qpower_0_le 2 ea ltac:(vm_compute; discriminate)).
  pose proof (Qpower_0_le 2 eb ltac:(vm_compute; discriminate)).
  eapply Qle_trans with (y:=2^ea * Qabs y).
  - apply Qmult_le_compat_r; assumption.
  - rewrite (Qmult_comm (2^ea) (Qabs y)), (Qmult_comm (2^ea) (2^eb)).
    apply Qmult_le_compat_r; assumption.
Qed.

Close Scope Q_scope.
Open Scope Z_scope.

(* Why a masked overflow cannot be repaired by changing tolerance:
   finite x^2 differs from x and 2*x for all x>=4. When x=1e308 both
   x^2 and 2*x round to +infinity in binary64, while the reference's
   256-bit BIGF retains their distinct exact magnitudes. This compares
   the mathematical target and a deliberately small exceptional-value
   ordering model. The exact binary64 bit-level SAT witnesses are tested
   separately: Inf <= Inf true, Inf-Inf=NaN, NaN comparison false. *)
Theorem exact_promoted_values_distinct x :
  4 <= x -> x < x*x /\ 2*x < x*x.
Proof. nia. Qed.

Inductive fp_class := Finite | Infinity | NotANumber.
Definition exceptional_le (a b:fp_class) :=
  match a,b with
  | NotANumber,_ | _,NotANumber => false
  | Infinity,Infinity => true
  | _,_ => false (* only use the exceptional cases in this model *)
  end.
Example old_ct_false_positive : exceptional_le Infinity Infinity = true.
Proof. reflexivity. Qed.
Example old_ct_false_negative : exceptional_le NotANumber Infinity = false.
Proof. reflexivity. Qed.

Print Assumptions bit_mask_round_down.
Print Assumptions pair_single_tail.
Print Assumptions aligned_chunk_in_bounds.
Print Assumptions checked_count_step.
Print Assumptions dense_prefix_step.
Print Assumptions rank1_reverse_in_bounds.
Print Assumptions checked_add_interval.
Print Assumptions checked_sub_interval.
Print Assumptions checked_mul_interval.
Print Assumptions magnitude_safe.
Print Assumptions old_upper_endpoint_negation_not_i64.
Print Assumptions reduce_partial_bound.
Print Assumptions checked_no_unproved_hidden_exception.
Print Assumptions old_div_only_guard_misses_multiply.
Print Assumptions filter_cannot_discard_unproved_overflow.
Print Assumptions ordinary_root_multiply_still_admitted.
Print Assumptions add_magnitude_bound.
Print Assumptions mul_magnitude_bound.
Print Assumptions exact_promoted_values_distinct.
Print Assumptions old_ct_false_positive.
Print Assumptions old_ct_false_negative.
Print Assumptions guarded_fp_add.
Print Assumptions guarded_fp_mul.

(* AplBuf f64_bound: positive owner facts certify all initialized elements.
   A view selects owner elements, never extends the owner. Every publishing
   mutation/reuse resets the optional metadata before writing. The model
   abstracts actual binary64 decoding and C reference ownership; the runtime
   tests exercise both reuse paths, signed-stride views, NaN and infinity. *)
Open Scope Q_scope.
Definition owner_bound (xs : list Q) (e : Z) :=
  Forall (fun x => Qabs x <= 2^e) xs.
Definition cache_valid (xs : list Q) (c : option Z) :=
  match c with Some e => owner_bound xs e | None => True end.

Theorem owner_bound_subset xs ys e :
  owner_bound xs e ->
  (forall y, In y ys -> In y xs) ->
  owner_bound ys e.
Proof.
  unfold owner_bound. intros H Hsub.
  apply Forall_forall. intros y Hy.
  apply Forall_forall with (x:=y) in H; auto.
Qed.

Theorem cache_reset_valid xs : cache_valid xs None.
Proof. exact I. Qed.

Theorem owner_bound_clone xs ys e :
  cache_valid xs (Some e) ->
  (forall y, In y ys -> In y xs) ->
  cache_valid ys (Some e).
Proof. simpl. apply owner_bound_subset. Qed.

Close Scope Q_scope.
Open Scope Z_scope.
(* Bias field reduction: max=2047 detects any nonfinite exponent; all
   remaining exponents use max(0, biased-1022), an upper exponent. *)
Theorem biased_max_bound b m :
  0 <= b <= m -> m < 2047 ->
  b - 1022 <= Z.max 0 (m - 1022) /\ 0 <= Z.max 0 (m - 1022) <= 1024.
Proof.
  intros. split.
  - eapply Z.le_trans; [|apply Z.le_max_r]. lia.
  - split; [apply Z.le_max_l|apply Z.max_lub; lia].
Qed.
Print Assumptions owner_bound_subset.
Print Assumptions cache_reset_valid.
Print Assumptions owner_bound_clone.
Print Assumptions biased_max_bound.
