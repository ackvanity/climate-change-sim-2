#include <exception>
#include <stdexcept>

struct klu_factorization_error : public std::exception {
  explicit klu_factorization_error() {}

  const char *what() const noexcept override {
    return "KLU factorization error (singular matrix?). EPS is designed to "
           "avoid this, so if you removed it, ADD IT BACK.";
  }
};

struct use_after_free_error : public std::exception {
  explicit use_after_free_error() {}

  const char *what() const noexcept override {
    return "Attempt to free an unallocated node.";
  }
};