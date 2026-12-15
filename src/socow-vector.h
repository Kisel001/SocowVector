//
// socow-vector.h
//
// Vector with small-object and copy-on-write optimizations module.
//

#pragma once

#include <algorithm>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>

namespace ct {

template <typename T, std::size_t SMALL_SIZE>
class SocowVector {
private:
  static_assert(std::is_copy_constructible_v<T>, "T must have a copy constructor");
  static_assert(std::is_nothrow_move_constructible_v<T>, "T must have a non-throwing move constructor");
  static_assert(std::is_copy_assignable_v<T>, "T must have a copy assignment operator");
  static_assert(std::is_nothrow_move_assignable_v<T>, "T must have a non-throwing move assignment operator");
  static_assert(std::is_nothrow_swappable_v<T>, "T must have a non-throwing swap");

  static_assert(SMALL_SIZE > 0, "SMALL_SIZE must be positive");

  struct Buffer {
    size_t ref_count;
    T arr[0];

    static Buffer* alloc(size_t capacity) {
      Buffer* buf = static_cast<Buffer*>(operator new(
          sizeof(Buffer) + capacity * sizeof(T),
          static_cast<std::align_val_t>(alignof(Buffer))
      ));
      buf->ref_count = 1;
      return buf;
    }

    static void dealloc(Buffer* buf) noexcept {
      operator delete(buf, static_cast<std::align_val_t>(alignof(Buffer)));
    }

    T* data() noexcept {
      return arr;
    }

    const T* data() const noexcept {
      return arr;
    }

    static Buffer* copy(const T* other, size_t size, size_t new_capacity) {
      Buffer* tmp = Buffer::alloc(new_capacity);

      try {
        std::uninitialized_copy(other, other + size, tmp->data());
      } catch (...) {
        Buffer::dealloc(tmp);
        throw;
      }

      return tmp;
    }

    static Buffer* moved_copy(T* other, size_t size, size_t new_capacity) {
      Buffer* tmp = Buffer::alloc(new_capacity);
      std::uninitialized_move(other, other + size, tmp->data());
      return tmp;
    }

    static void remove_ref(Buffer* buf, size_t size) noexcept {
      buf->ref_count--;

      if (buf->ref_count == 0) {
        std::destroy_n(buf->data(), size);
        dealloc(buf);
      }
    }
  };

  size_t _capacity;
  size_t _size;

  union {
    alignas(T) std::byte small_data[sizeof(T) * SMALL_SIZE];
    Buffer* big_data;
  } _data;

  bool is_small() const noexcept {
    return capacity() == SMALL_SIZE;
  }

  bool is_big() const noexcept {
    return !is_small();
  }

  bool need_to_detach() const noexcept {
    return is_big() && _data.big_data->ref_count > 1;
  }

  void activate_small_data() noexcept {
    new (_data.small_data) std::byte[sizeof(T) * SMALL_SIZE];
  }

  T* get_ptr() noexcept {
    if (is_small()) {
      return reinterpret_cast<T*>(_data.small_data);
    }
    return _data.big_data->data();
  }

  const T* get_ptr() const noexcept {
    if (is_small()) {
      return reinterpret_cast<const T*>(_data.small_data);
    }
    return _data.big_data->data();
  }

  void copy_big_to_small() {
    Buffer* tmp = _data.big_data;
    activate_small_data();

    try {
      std::uninitialized_copy(tmp->data(), tmp->data() + size(), reinterpret_cast<T*>(_data.small_data));
    } catch (...) {
      _data.big_data = tmp;
      throw;
    }

    Buffer::remove_ref(tmp, size());
    _capacity = SMALL_SIZE;
  }

  void move_big_to_small() {
    Buffer* tmp = _data.big_data;
    activate_small_data();

    std::uninitialized_move(tmp->data(), tmp->data() + size(), reinterpret_cast<T*>(_data.small_data));

    Buffer::remove_ref(tmp, size());
    _capacity = SMALL_SIZE;
  }

  void move_to_big(size_t new_capacity) {
    Buffer* tmp = Buffer::moved_copy(get_ptr(), size(), new_capacity);

    if (is_small()) {
      std::destroy_n(get_ptr(), size());
    } else {
      Buffer::remove_ref(_data.big_data, size());
    }

    _data.big_data = tmp;
    _capacity = new_capacity;
  }

  void detach(size_t new_capacity) {
    if (new_capacity < SMALL_SIZE) {
      new_capacity = SMALL_SIZE;
    }

    if (need_to_detach()) {
      if (new_capacity == SMALL_SIZE) {
        copy_big_to_small();
      } else {
        Buffer* tmp = Buffer::copy(_data.big_data->data(), size(), new_capacity);
        Buffer::remove_ref(_data.big_data, size());
        _data.big_data = tmp;
      }

      _capacity = new_capacity;
    }
  }

  void detach() {
    detach(capacity());
  }

  void force_clear() noexcept {
    if (is_big()) {
      Buffer::remove_ref(_data.big_data, size());
    } else {
      std::destroy_n(get_ptr(), size());
    }

    _size = 0;
    _capacity = SMALL_SIZE;
  }

public:
  using ValueType = T;

  using Reference = T&;
  using ConstReference = const T&;

  using Pointer = T*;
  using ConstPointer = const T*;

  using Iterator = Pointer;
  using ConstIterator = ConstPointer;

  SocowVector() noexcept
      : _capacity(SMALL_SIZE)
      , _size(0) {
    activate_small_data();
  }

  SocowVector(const SocowVector& other)
      : _capacity(other._capacity)
      , _size(other._size) {
    if (other.is_small()) {
      activate_small_data();
      std::uninitialized_copy(other.get_ptr(), other.get_ptr() + size(), get_ptr());
    } else {
      _data.big_data = other._data.big_data;
      _data.big_data->ref_count++;
    }
  }

  SocowVector(SocowVector&& other) noexcept
      : SocowVector() {
    swap(other);
  }

  SocowVector& operator=(const SocowVector& other) {
    if (this == &other) {
      return *this;
    }

    SocowVector tmp(other);
    *this = std::move(tmp);
    return *this;
  }

  SocowVector& operator=(SocowVector&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    if (other.is_small()) {
      force_clear();
      activate_small_data();

      _capacity = other._capacity;
      _size = other._size;
      std::uninitialized_move_n(other.get_ptr(), other.size(), get_ptr());
      return *this;
    }
    if (is_small()) {
      force_clear();

      _capacity = other._capacity;
      _size = other._size;
      _data.big_data = other._data.big_data;
      _data.big_data->ref_count++;

      other.force_clear();
      other.activate_small_data();
      return *this;
    }

    swap(other);
    return *this;
  }

  ~SocowVector() noexcept {
    force_clear();
  }

  size_t capacity() const noexcept {
    return _capacity;
  }

  size_t size() const noexcept {
    return _size;
  }

  bool empty() const noexcept {
    return size() == 0;
  }

  Pointer data() {
    detach();
    return get_ptr();
  }

  ConstPointer data() const noexcept {
    return get_ptr();
  }

  Reference operator[](size_t index) {
    return data()[index];
  }

  ConstReference operator[](size_t index) const noexcept {
    return data()[index];
  }

  Reference front() {
    return data()[0];
  }

  ConstReference front() const noexcept {
    return data()[0];
  }

  Reference back() {
    return data()[size() - 1];
  }

  ConstReference back() const noexcept {
    return data()[size() - 1];
  }

  void push_back(const T& value) {
    insert(get_ptr() + size(), value);
  }

  void push_back(T&& value) {
    insert(get_ptr() + size(), std::move(value));
  }

  void pop_back() {
    erase(get_ptr() + size() - 1);
  }

  void reserve(size_t new_capacity) {
    if (new_capacity <= size()) {
      return;
    }

    detach(std::max(size(), std::max(new_capacity, SMALL_SIZE)));

    if (capacity() >= new_capacity) {
      return;
    }

    move_to_big(new_capacity);
  }

  void shrink_to_fit() {
    detach(std::max(size(), SMALL_SIZE));

    if (std::max(size(), SMALL_SIZE) == capacity()) {
      return;
    }

    if (size() <= SMALL_SIZE) {
      move_big_to_small();
    } else {
      move_to_big(size());
    }
  }

  void clear() noexcept {
    if (need_to_detach()) {
      Buffer::remove_ref(_data.big_data, size());
      _capacity = SMALL_SIZE;
      activate_small_data();
    } else {
      std::destroy_n(get_ptr(), size());
    }

    _size = 0;
  }

  void swap(SocowVector& other) noexcept {
    if (this == &other) {
      return;
    }

    if ((other.is_small() && is_big()) || (other.is_small() && is_small() && size() < other.size())) {
      other.swap(*this);
      return;
    }

    if (other.is_big() && is_big()) {
      std::swap(_data.big_data, other._data.big_data);
    } else if (other.is_small() && is_small()) {
      for (size_t i = 0; i < std::min(size(), other.size()); i++) {
        std::swap(get_ptr()[i], other.get_ptr()[i]);
      }

      for (size_t i = other.size(); i < size(); i++) {
        new (other.get_ptr() + i) T(std::move(get_ptr()[i]));
        (get_ptr() + i)->~T();
      }
    } else {
      Buffer* tmp = other._data.big_data;

      other.activate_small_data();
      T* data = reinterpret_cast<T*>(other._data.small_data);

      for (size_t i = 0; i < size(); i++) {
        new (data + i) T(std::move(get_ptr()[i]));
        (get_ptr() + i)->~T();
      }

      _data.big_data = tmp;
    }

    std::swap(_capacity, other._capacity);
    std::swap(_size, other._size);
  }

  Iterator begin() {
    return data();
  }

  Iterator end() {
    return begin() + size();
  }

  ConstIterator begin() const noexcept {
    return data();
  }

  ConstIterator end() const noexcept {
    return begin() + size();
  }

private:
  template <typename U>
  Iterator insert_to_me_end(U&& value) {
    new (data() + size()) T(std::forward<U>(value));
    _size++;
    return begin() + size() - 1;
  }

  template <typename U>
  Iterator insert_to_me(size_t pos, U&& value) {
    if (pos == size()) {
      return insert_to_me_end(std::forward<U>(value));
    }

    T tmp(std::forward<U>(value));

    for (size_t i = 0; i < size() - pos; i++) {
      new (get_ptr() + size() - i) T(std::move(get_ptr()[size() - i - 1]));
      (get_ptr() + size() - i - 1)->~T();
    }

    new (data() + pos) T(std::move(tmp));
    _size++;
    return begin() + pos;
  }

  template <typename U>
  static void insert_and_copy(const T* src, T* dst, size_t size, size_t pos, U&& value) {
    std::uninitialized_copy_n(src, pos, dst);

    try {
      std::uninitialized_copy_n(src + pos, size - pos, dst + pos + 1);
      try {
        new (dst + pos) T(std::forward<U>(value));
      } catch (...) {
        std::destroy_n(dst + pos + 1, size - pos);
        throw;
      }
    } catch (...) {
      std::destroy_n(dst, pos);
      throw;
    }
  }

  template <typename U>
  static void insert_and_move(T* src, T* dst, size_t size, size_t pos, U&& value) {
    new (dst + pos) T(std::forward<U>(value));

    std::uninitialized_move_n(src, pos, dst);
    std::uninitialized_move_n(src + pos, size - pos, dst + pos + 1);
  }

  template <typename U>
  Buffer* create_buf_and_move(size_t pos, U&& value) {
    Buffer* buf = Buffer::alloc(2 * size() + 1);

    try {
      insert_and_move(get_ptr(), buf->data(), size(), pos, std::forward<U>(value));
    } catch (...) {
      Buffer::dealloc(buf);
      throw;
    }

    return buf;
  }

public:
  template <typename U>
  Iterator insert(ConstIterator pos, U&& value) {
    size_t pos1 = pos - get_ptr();

    if (is_big()) {
      // Is big
      if (need_to_detach()) {
        // We need to detach
        if (size() + 1 <= SMALL_SIZE) {
          // Copy to small
          Buffer* tmp = _data.big_data;
          activate_small_data();

          try {
            insert_and_copy(tmp->data(), reinterpret_cast<T*>(_data.small_data), size(), pos1, std::forward<U>(value));
          } catch (...) {
            _data.big_data = tmp;
            throw;
          }

          Buffer::remove_ref(tmp, size());
          _size++;
          _capacity = SMALL_SIZE;
        } else {
          // Copy to new big
          Buffer* buf = Buffer::alloc(2 * size() + 1);

          try {
            insert_and_copy(_data.big_data->data(), buf->data(), size(), pos1, std::forward<U>(value));
          } catch (...) {
            Buffer::dealloc(buf);
            throw;
          }

          Buffer::remove_ref(_data.big_data, size());
          _capacity = 2 * size() + 1;
          _size++;
          _data.big_data = buf;
        }
      } else if (size() == capacity()) {
        // Need to reallocate current buffer
        Buffer* buf = create_buf_and_move(pos1, std::forward<U>(value));

        Buffer::remove_ref(_data.big_data, size());
        _capacity = 2 * size() + 1;
        _size++;
        _data.big_data = buf;
      } else {
        // Standart case
        return insert_to_me(pos1, std::forward<U>(value));
      }
    } else if (is_small()) {
      // Is small
      if (size() + 1 <= SMALL_SIZE) {
        // Stay small
        return insert_to_me(pos1, std::forward<U>(value));
      } else {
        // Move to new big
        Buffer* buf = create_buf_and_move(pos1, std::forward<U>(value));

        std::destroy_n(get_ptr(), size());
        _capacity = 2 * size() + 1;
        _size++;
        _data.big_data = buf;
      }
    }

    return begin() + pos1;
  }

  Iterator erase(ConstIterator pos) {
    return erase(pos, pos + 1);
  }

private:
  static void copy_erased(const T* src, T* dst, size_t size1, size_t erased_size, size_t size2) {
    std::uninitialized_copy_n(src, size1, dst);

    try {
      std::uninitialized_copy_n(src + size1 + erased_size, size2, dst + size1);
    } catch (...) {
      std::destroy_n(dst, size1);
      throw;
    }
  }

public:
  Iterator erase(ConstIterator first, ConstIterator last) {
    size_t pos = first - get_ptr();
    size_t size_to_erase = last - first;

    if (need_to_detach()) {
      // Need to detach
      Buffer* tmp = _data.big_data;

      // Move to small
      if (size() - size_to_erase <= SMALL_SIZE) {
        activate_small_data();
        T* data = reinterpret_cast<T*>(_data.small_data);

        try {
          copy_erased(tmp->data(), data, pos, size_to_erase, size() - size_to_erase - pos);
        } catch (...) {
          _data.big_data = tmp;
          throw;
        }

        _capacity = SMALL_SIZE;
      } else {
        // Move to big
        _data.big_data = Buffer::alloc(capacity());

        try {
          copy_erased(tmp->data(), _data.big_data->data(), pos, size_to_erase, size() - size_to_erase - pos);
        } catch (...) {
          Buffer::dealloc(_data.big_data);
          _data.big_data = tmp;
          throw;
        }
      }
      Buffer::remove_ref(tmp, size());
    } else if (size_to_erase != 0) {
      std::destroy_n(get_ptr() + pos, size_to_erase);
      for (size_t i = 0; i < size() - size_to_erase - pos; i++) {
        new (get_ptr() + pos + i) T(std::move(get_ptr()[pos + i + size_to_erase]));
        (get_ptr() + pos + size_to_erase + i)->~T();
      }
    }

    _size -= size_to_erase;
    return begin() + pos;
  }
};

} // namespace ct
