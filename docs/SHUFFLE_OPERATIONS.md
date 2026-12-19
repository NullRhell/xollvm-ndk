# Shuffle Operations

O pass `shuffle` embaralha a ordem de pares adjacentes de instruções independentes dentro do mesmo basic block.

## Objetivo

Aumentar a diversidade da ordem local das operações sem introduzir novas instruções nem alterar o fluxo de controle. A implementação atual é deliberadamente conservadora e não tenta reproduzir as transformações MIR do Polaris.

## Sintaxe por função

```cpp
__attribute__((annotate("obf: shuffle(prob=35,maxSites=32)")))
int verify_token(unsigned a, unsigned b) {
    unsigned x = a + 7;
    unsigned y = b ^ 0x51;
    unsigned z = x * 3;
    return (int)(y + z);
}
```

Parâmetros:

| Parâmetro | Padrão | Limites | Descrição |
|---|---:|---:|---|
| `prob` | 35 | 0–100 | Chance de trocar cada par elegível. |
| `maxSites` | 32 | 0–10000 | Máximo de trocas por função; 0 = sem limite explícito. |

Também pode ser habilitado globalmente pelo perfil padrão:

```text
-mllvm -obf-default=shuffle(prob=25,maxSites=16)
```

A anotação explícita da função continua sendo a forma preferida para selecionar código sensível.

## Restrições de segurança

O pass só considera pares adjacentes dentro do mesmo basic block. Ambos precisam ser operações inteiras puras suportadas (add/sub/mul/and/or/xor/shifts), comparações inteiras ou casts. Não move instruções através de:

- Loads, stores, atomics, fences ou qualquer operação que leia/escreva memória.
- Chamadas, inline assembly, terminadores ou instruções com efeitos colaterais.
- PHIs, allocas, EH pads ou intrínsecos de debug.

Funções com EH pads, callbr, musttail, naked, returns_twice, interrupt ou presplitcoroutine são ignoradas. O pass não faz speculation, não cria blocos e não altera o número de instruções.

## Ordenação no pipeline

O pass executa depois de `mba` e `substitution`, e antes de `split`, `bcf` e `flattening`. Assim, as transformações aritméticas ocorrem primeiro e as alterações de CFG depois.

## Limitações

- Esta primeira versão troca apenas pares adjacentes; não implementa análise global de dependências nem embaralhamento entre blocos.
- Não substitui a instruction substitution em MIR do Polaris.
- A implementação foi adicionada ao código, mas ainda precisa de build e testes diferenciais com LLVM 21.1.8/NDK r30/AArch64 antes de uso em produção.
