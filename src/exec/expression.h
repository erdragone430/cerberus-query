// Vectorized expression evaluation. One ExprEval per operator instance: it
// owns the scratch columns for its intermediate results.
#pragma once
#include <vector>

#include "common/vector.h"
#include "plan/expr.h"

namespace cq {

class ExprEval {
 public:
  // Column references in `expr` are positions in the input batch.
  ExprEval(const ExprPtr& expr, MemoryClient& client, uint32_t capacity);

  // Values are computed at the selected rows only, at their original
  // positions; other rows hold garbage. Rows that are not selected can never
  // raise an error.
  Vector eval(const Batch& batch, const uint32_t* sel, uint32_t n);

  // Writes the rows where the predicate is true (not NULL) to `out`, which may
  // be `sel` itself. Returns their number.
  uint32_t select(const Batch& batch, const uint32_t* sel, uint32_t n, uint32_t* out);

  Type type() const { return expr_->type; }

 private:
  Vector eval_arith(const Vector& a, const Vector& b, const uint32_t* sel, uint32_t n);
  Vector eval_cast(const Vector& a, const uint32_t* sel, uint32_t n);
  Vector eval_logic(const Batch& batch, const uint32_t* sel, uint32_t n);
  Vector null_result() const;
  // Validity of a result that is NULL whenever a or b is.
  const uint64_t* merge_valid(const Vector& a, const Vector& b, uint32_t rows) const;

  ExprPtr expr_;
  std::vector<ExprEval> args_;
  VectorBuffer out_;
  alignas(16) char constant_[16] = {};
};

}  // namespace cq
