#pragma once

#include <cstddef>
#include <memory>
#include <vector>

namespace velox {

// Lista só de leitura dentro do retrato do estado. Cada mudança (alguém começou a falar) gera um retrato novo, e copiar
// servidores, membros e amigos que continuam iguais era quase todo o custo: se nada mudou, aponta para a lista anterior
template <class T>
class SharedPart {
public:
    using const_iterator = typename std::vector<T>::const_iterator;

    void Set(const std::vector<T>& cur, const SharedPart* prev) {
        data_ = (prev && *prev->data_ == cur) ? prev->data_ : std::make_shared<const std::vector<T>>(cur);
    }

    // Aponta para a mesma lista (nada mudou)? Não compara o conteúdo
    bool Same(const SharedPart& o) const { return data_ == o.data_; }

    operator const std::vector<T>&() const { return *data_; }
    const_iterator begin() const { return data_->begin(); }
    const_iterator end() const { return data_->end(); }
    size_t size() const { return data_->size(); }
    bool empty() const { return data_->empty(); }
    const T& operator[](size_t i) const { return (*data_)[i]; }
    const T& front() const { return data_->front(); }

private:
    static const std::shared_ptr<const std::vector<T>>& Empty() {
        static const auto kEmpty = std::make_shared<const std::vector<T>>();
        return kEmpty;
    }
    std::shared_ptr<const std::vector<T>> data_ = Empty();
};

} // namespace velox
