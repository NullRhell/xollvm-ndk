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

São reescritos GEPs em address space 0 com offset constante conhecido pelo `DataLayout`:

- Struct não opaca com índices `{0, field}`.
- Array com índices `{0, N}`.
- GEP de um único índice constante `N != 0`, inclusive `getelementptr i8, ptr %p, i64 48` gerado por `-O2` para vtables JNI.

O offset em bytes é reconstruído com MBA/constantes partidas misturadas a loads voláteis, fixado num slot volátil e somado ao ponteiro via `ptrtoint`/`inttoptr`, de modo que imediatos como `+0x30` não permanecem no disassembly nem voltam a ser dobrados pelo backend AArch64 em `ldr [base, #imm]`. A transformação não altera layout, alinhamento nem ABI. GEPs dinâmicos, structs opacas e address spaces especiais não são tocados.

## Validação pendente

O pass foi integrado ao pipeline e existe um caso de runtime com struct agregada em `utils/cases/passes.py`. Ainda é necessário executar build e testes diferenciais no LLVM 21.1.8/NDK r30/AArch64, inclusive com `-O0`, `-O2`, LTO e structs packed/nested, antes de recomendar uso em produção.
