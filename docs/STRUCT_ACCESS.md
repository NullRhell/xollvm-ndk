# Struct Access

O pass `structaccess` transforma acessos diretos a campos de structs em GEPs de byte-offset. Em vez de manter a expressão tipada `getelementptr %Struct, ptr %base, 0, field`, o IR passa a calcular o endereço a partir do primeiro byte do mesmo objeto e do offset fornecido pelo `DataLayout`.

## Sintaxe

```cpp
__attribute__((annotate("obf: structaccess(prob=70,maxSites=24)")))
uint32_t read_field(const struct Record *record) {
    return record->secret ^ record->flags;
}
```

Também pode ser ativado no perfil global:

```text
-mllvm -obf-default=structaccess(prob=50,maxSites=16)
```

| Parâmetro | Padrão | Limites | Descrição |
|---|---:|---:|---|
| `prob` | 70 | 0–100 | Chance por GEP elegível. |
| `maxSites` | 24 | 0–10000 | Máximo de GEPs reescritos por função; 0 = sem limite explícito. |

## Escopo da primeira versão

Para limitar risco de ABI e proveniência de ponteiros, somente são reescritos GEPs que atendem a todos os critérios:

- Struct não opaca e com layout conhecido pelo `DataLayout`.
- Exatamente dois índices constantes: `{0, field}`.
- GEP `inbounds`.
- Address space 0.
- Campo dentro dos limites da struct.

A transformação não altera o layout, o alinhamento, os offsets, o tamanho da struct, nem os tipos dos loads/stores. Ela altera apenas a forma de calcular o endereço do campo. GEPs dinâmicos, structs opacas, address spaces especiais e acessos aninhados não são tocados.

## Validação pendente

O pass foi integrado ao pipeline e existe um caso de runtime com struct agregada em `utils/cases/passes.py`. Ainda é necessário executar build e testes diferenciais no LLVM 21.1.8/NDK r30/AArch64, inclusive com `-O0`, `-O2`, LTO e structs packed/nested, antes de recomendar uso em produção.
