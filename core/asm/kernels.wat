;; Hand-written WebAssembly SIMD kernels for the zoom pyramid.
;;
;; The module imports the core module's linear memory, so it works in place on the
;; time bins the C++ engine produced: no copies between the two modules.
;;
;;   halve(dst, src, n)  dst[i] = src[2i] + src[2i+1]   for i in [0, n)   (u32)
;;   add(dst, src, n)    dst[i] += src[i]               for i in [0, n)   (u32)
;;
;; halve is the step from one zoom level to the next coarser one: 4 output bins per
;; iteration from two 128-bit loads, the even and odd lanes separated with two byte
;; shuffles and summed with one i32x4.add.
(module
  (import "env" "memory" (memory 1))

  (func (export "halve") (param $dst i32) (param $src i32) (param $n i32)
    (local $i i32) (local $s i32) (local $a v128) (local $b v128)
    (block $vec_done
      (loop $vec
        (br_if $vec_done (i32.gt_u (i32.add (local.get $i) (i32.const 4)) (local.get $n)))
        (local.set $s (i32.add (local.get $src) (i32.shl (local.get $i) (i32.const 3))))
        (local.set $a (v128.load (local.get $s)))
        (local.set $b (v128.load offset=16 (local.get $s)))
        (v128.store
          (i32.add (local.get $dst) (i32.shl (local.get $i) (i32.const 2)))
          (i32x4.add
            ;; even lanes: a0 a2 b0 b2
            (i8x16.shuffle 0 1 2 3 8 9 10 11 16 17 18 19 24 25 26 27 (local.get $a) (local.get $b))
            ;; odd lanes:  a1 a3 b1 b3
            (i8x16.shuffle 4 5 6 7 12 13 14 15 20 21 22 23 28 29 30 31 (local.get $a) (local.get $b))))
        (local.set $i (i32.add (local.get $i) (i32.const 4)))
        (br $vec)))
    (block $tail_done
      (loop $tail
        (br_if $tail_done (i32.ge_u (local.get $i) (local.get $n)))
        (local.set $s (i32.add (local.get $src) (i32.shl (local.get $i) (i32.const 3))))
        (i32.store
          (i32.add (local.get $dst) (i32.shl (local.get $i) (i32.const 2)))
          (i32.add (i32.load (local.get $s)) (i32.load offset=4 (local.get $s))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $tail))))

  (func (export "add") (param $dst i32) (param $src i32) (param $n i32)
    (local $i i32) (local $d i32) (local $s i32)
    (block $vec_done
      (loop $vec
        (br_if $vec_done (i32.gt_u (i32.add (local.get $i) (i32.const 4)) (local.get $n)))
        (local.set $d (i32.add (local.get $dst) (i32.shl (local.get $i) (i32.const 2))))
        (local.set $s (i32.add (local.get $src) (i32.shl (local.get $i) (i32.const 2))))
        (v128.store (local.get $d) (i32x4.add (v128.load (local.get $d)) (v128.load (local.get $s))))
        (local.set $i (i32.add (local.get $i) (i32.const 4)))
        (br $vec)))
    (block $tail_done
      (loop $tail
        (br_if $tail_done (i32.ge_u (local.get $i) (local.get $n)))
        (local.set $d (i32.add (local.get $dst) (i32.shl (local.get $i) (i32.const 2))))
        (local.set $s (i32.add (local.get $src) (i32.shl (local.get $i) (i32.const 2))))
        (i32.store (local.get $d) (i32.add (i32.load (local.get $d)) (i32.load (local.get $s))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $tail))))
)
