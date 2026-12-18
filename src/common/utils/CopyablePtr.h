#include <memory>

namespace hf3fs {

template <class T>
class CopyablePtr : public std::unique_ptr<T> {
 public:
  constexpr CopyablePtr() = default;
  constexpr CopyablePtr(std::nullptr_t)
      : CopyablePtr() {}
  CopyablePtr(const CopyablePtr &other)
      : std::unique_ptr<T>(clone(other)) {}
  CopyablePtr(CopyablePtr &&) = default;
  CopyablePtr(const std::unique_ptr<T> &other)
      : std::unique_ptr<T>(clone(other)) {}
  CopyablePtr(std::unique_ptr<T> &&other)
      : std::unique_ptr<T>(std::move(other)) {}

  CopyablePtr &operator=(const CopyablePtr &other) {
    if (this != std::addressof(other)) {
      auto copy = clone(other);
      this->swap(copy);
    }
    return *this;
  }

  CopyablePtr &operator=(CopyablePtr &&other) {
    if (this != std::addressof(other)) {
      std::unique_ptr<T> copy = std::move(other);
      this->swap(copy);
    }
    return *this;
  }

 private:
  static std::unique_ptr<T> clone(const std::unique_ptr<T> &from) {
    return from == nullptr ? nullptr : std::make_unique<T>(*from);
  }
};

}  // namespace hf3fs
