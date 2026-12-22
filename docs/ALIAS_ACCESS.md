# Alias Access

O pass `aliasaccess` adiciona uma camada de indireção por slot de ponteiro para acessos diretos a variáveis locais alocadas na stack. É uma primeira implementação conservadora inspirada no Alias Access do Polaris.

## Uso

Por função:

```cpp
__attribute__((annotate("obf: aliasaccess(prob=60,maxSites=16)")))
uint32_t verify(uint32_t input, uint32_t key) {
    uint32_t local = input ^ key;
    local += 0x13579BDFu;
    return local;
}
```

Globalmente, pelo perfil padrão:

```text
-mllvm -obf-default=aliasaccess(prob=40,maxSites=8)
```

| Parâmetro | Padrão | Limites | Descrição |
|---|---:|---:|---|
| `prob` | 60 | 0–100 | Chance de transformar cada alloca elegível. |
| `maxSites` | 16 | 0–10000 | Máximo de variáveis locais por função; 0 = sem limite explícito. |

## O que a primeira versão transforma

Somente allocas estáticas no bloco de entrada, address space 0, com contagem constante igual a 1 e alinhamento até 16 bytes. Todos os usos precisam ser loads/stores diretos, não voláteis e não atômicos. Para cada variável selecionada, o pass:

1. Cria um slot local que armazena o ponteiro da variável original.
2. Inicializa o slot com o endereço da alloca original, usando `store volatile`.
3. Carrega o ponteiro do slot com `load volatile` antes de cada load/store original e redireciona o acesso.

Isso introduz um nível de aliasing sem alterar o tipo, tamanho, alinhamento ou posição da variável original.

## Casos deliberadamente ignorados

- Ponteiros que escapam, são retornados, passados a chamadas ou armazenados em outras estruturas.
- GEPs, bitcasts, usos indiretos ou intrínsecos de lifetime.
- Acessos volatile/atomic, allocas dinâmicas, arrays, address spaces especiais.
- Funções com EH, callbr, musttail, naked, returns_twice, interrupt ou presplitcoroutine.

## Diferença em relação ao Polaris

O Polaris descreve uma rede de aliases com múltiplos níveis e estruturas auxiliares. Esta primeira versão do Archaic usa somente um slot local por variável. É intencionalmente menor e mais fácil de validar no LLVM 21/AArch64. Não deve ser apresentada como um port integral do algoritmo Polaris.

## Validação pendente

Há um fixture dedicado compilado pelo harness em `-O0`, com gate de IR para confirmar o slot e o load de ponteiro. Ainda é necessário executar os testes de runtime e equivalência no build LLVM 21.1.8/NDK r30/AArch64, além de verificar a sobrevivência da transformação após otimizações.
