#include "lsm/merging_iterator.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <queue>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/internal_key.h"

namespace lsm {
namespace {

class MergingIterator final : public InternalIterator {
 public:
  explicit MergingIterator(
      std::vector<std::unique_ptr<InternalIterator>> children)
      : children_(std::move(children)), heap_(HeapCompare(&children_)) {}

  bool Valid() const override { return status_.ok() && !heap_.empty(); }

  void SeekToFirst() override {
    ClearHeap();
    status_ = Status::Ok();
    for (size_t i = 0; i < children_.size(); ++i) {
      children_[i]->SeekToFirst();
      if (!children_[i]->status().ok()) {
        status_ = children_[i]->status();
        ClearHeap();
        return;
      }
      if (children_[i]->Valid()) {
        heap_.push(i);
      }
    }
  }

  void Seek(std::string_view target_internal_key) override {
    ClearHeap();
    status_ = Status::Ok();
    for (size_t i = 0; i < children_.size(); ++i) {
      children_[i]->Seek(target_internal_key);
      if (!children_[i]->status().ok()) {
        status_ = children_[i]->status();
        ClearHeap();
        return;
      }
      if (children_[i]->Valid()) {
        heap_.push(i);
      }
    }
  }

  void Next() override {
    assert(Valid());
    const size_t idx = heap_.top();
    heap_.pop();
    children_[idx]->Next();
    if (!children_[idx]->status().ok()) {
      status_ = children_[idx]->status();
      ClearHeap();
      return;
    }
    if (children_[idx]->Valid()) {
      heap_.push(idx);
    }
  }

  std::string_view key() const override {
    assert(Valid());
    return children_[heap_.top()]->key();
  }

  std::string_view value() const override {
    assert(Valid());
    return children_[heap_.top()]->value();
  }

  Status status() const override { return status_; }

 private:
  struct HeapCompare {
    const std::vector<std::unique_ptr<InternalIterator>>* children{nullptr};

    explicit HeapCompare(
        const std::vector<std::unique_ptr<InternalIterator>>* c)
        : children(c) {}

    bool operator()(size_t a, size_t b) const noexcept {
      // std::priority_queue is a max-heap, so invert to pop the smallest key.
      const int cmp = CompareEncodedInternalKey((*children)[a]->key(),
                                                (*children)[b]->key());
      if (cmp != 0) {
        return cmp > 0;
      }
      // Deterministic tie-breaker: earlier child index (newer source) wins first.
      return a > b;
    }
  };

  void ClearHeap() {
    while (!heap_.empty()) {
      heap_.pop();
    }
  }

  std::vector<std::unique_ptr<InternalIterator>> children_;
  std::priority_queue<size_t, std::vector<size_t>, HeapCompare> heap_;
  Status status_;
};

}  // namespace

std::unique_ptr<InternalIterator> NewMergingIterator(
    std::vector<std::unique_ptr<InternalIterator>> children) {
  return std::make_unique<MergingIterator>(std::move(children));
}

DBIterator::DBIterator(std::unique_ptr<InternalIterator> internal_iter,
                       uint64_t read_seq,
                       std::shared_ptr<const void> lifetime_pin)
    : lifetime_pin_(std::move(lifetime_pin)),
      internal_iter_(std::move(internal_iter)),
      read_seq_(read_seq) {}

bool DBIterator::Valid() const {
  return status_.ok() && valid_;
}

void DBIterator::SeekToFirst() {
  valid_ = false;
  skipping_current_user_ = false;
  saved_user_key_.clear();
  saved_value_.clear();
  status_ = Status::Ok();
  internal_iter_->SeekToFirst();
  FindNextUserEntry();
}

void DBIterator::Seek(std::string_view user_key) {
  valid_ = false;
  skipping_current_user_ = false;
  saved_user_key_.clear();
  saved_value_.clear();
  status_ = Status::Ok();
  internal_iter_->Seek(MakeLookupInternalKey(user_key, read_seq_));
  FindNextUserEntry();
}

void DBIterator::Next() {
  assert(Valid());
  valid_ = false;
  internal_iter_->Next();
  FindNextUserEntry();
}

std::string_view DBIterator::key() const {
  assert(Valid());
  return saved_user_key_;
}

std::string_view DBIterator::value() const {
  assert(Valid());
  return saved_value_;
}

Status DBIterator::status() const {
  return status_;
}

void DBIterator::FindNextUserEntry() {
  while (true) {
    if (!internal_iter_->status().ok()) {
      status_ = internal_iter_->status();
      valid_ = false;
      return;
    }
    if (!internal_iter_->Valid()) {
      valid_ = false;
      return;
    }

    InternalKey ikey;
    if (!internal_iter_->DecodeKey(&ikey)) {
      status_ = Status::Corruption("DBIterator encountered corrupt InternalKey");
      valid_ = false;
      return;
    }

    if (skipping_current_user_ && ikey.user_key == saved_user_key_) {
      internal_iter_->Next();
      continue;
    }
    if (ikey.seq_no > read_seq_) {
      internal_iter_->Next();
      continue;
    }

    saved_user_key_.assign(ikey.user_key.data(), ikey.user_key.size());
    skipping_current_user_ = true;

    if (ikey.op_type == OpType::kDelete) {
      // Tombstone masks all older versions of saved_user_key_.
      internal_iter_->Next();
      continue;
    }
    if (ikey.op_type != OpType::kPut) {
      status_ = Status::Corruption("DBIterator encountered invalid OpType");
      valid_ = false;
      return;
    }

    const std::string_view val = internal_iter_->value();
    saved_value_.assign(val.data(), val.size());
    valid_ = true;
    return;
  }
}

}  // namespace lsm
