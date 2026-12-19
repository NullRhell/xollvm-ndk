# Passes indiretos: `indbr`, `icall` e `indgv`

O recurso **Call Hiding** é disponibilizado pelo passe `icall` e pelos aliases `callhiding`, `call-hiding` e `callhide`. Ele substitui chamadas diretas elegíveis por chamadas indiretas resolvidas por uma tabela de ponteiros criptografados. A transformação é configurada individualmente em cada função, por meio da anotação `obf:`.

Os três passes ocultam referências diretas usando uma tabela de ponteiros criptografados. Eles compartilham a implementação `EncryptedPtrTable` e as opções de anotação `prob`, `maxSites`, `level` e `scope`.

## Compatibilidade com PIC e Android

A tabela armazenada no binário é uma variável global privada do tipo `[N x i64]`, inicializada com `zeroinitializer` e alocada em BSS. Os endereços reais são materializados durante a execução, dentro de uma função inicializadora, em vez de ficarem gravados como relocations na inicialização estática da tabela.

A codificação de cada entrada segue o formato:

```text
enc = (ptrtoint(target) - ptrtoint(table)) xor key
```

No ponto de uso, o pass lê a entrada, aplica XOR, soma a base da tabela e converte o resultado de volta para ponteiro.

A tabela possui um estado de inicialização:

- `0`: ainda não inicializada;
- `1`: uma thread assumiu a inicialização;
- `2`: inicialização concluída.

O caminho de inicialização usa compare-exchange e operações atômicas acquire/release. As threads concorrentes aguardam a publicação do estado concluído. Os acessos `volatile` aos slots não são usados como mecanismo de sincronização.

> **Validação pendente:** a implementação do protocolo atômico precisa ser compilada e exercitada em testes concorrentes nas arquiteturas suportadas. A presença das instruções atômicas no LLVM IR, isoladamente, não prova ausência de condições de corrida em execução.

O endereço relativo é calculado em tempo de execução, permitindo que a tabela acompanhe o endereço efetivo do módulo após ASLR. A compatibilidade final com cada ABI deve ser confirmada por build e inspeção do ELF gerado.

## O que cada pass transforma

| Pass | Transforma | Mantém sem alteração |
|---|---|---|
| `indbr` | `br` e `br` condicionais | `switch`, `indirectbr`, branches em regiões EH e arestas de unwind de `invoke` |
| `icall` | `call` e `invoke` diretos para funções conhecidas | intrinsics, inline asm, `musttail`, varargs, `llvm.*` e funções auxiliares do xOLLVM |
| `indgv` | usos de variáveis globais em instruções | TLS, `llvm.*`, metadados, buffers do `strenc`, address spaces não nulos, inline asm e regiões EH não regraváveis |

O `indbr` divide arestas críticas antes de transformar o terminador em `indirectbr`. Todos os `blockaddress` emitidos são listados como destinos válidos do `indirectbr` correspondente.

O `indgv` mantém acessos atômicos e voláteis nas instruções originais: o pass substitui o endereço usado, não remove os qualificadores de memória da operação. Variáveis TLS ficam diretas porque seu endereço depende da thread.

## Ordem do pipeline

- `indbr`: depois de `bcf`, `split` e `flattening`; antes de `adec`. É incompatível com `vm`.
- `icall`: depois de `flattening` e `vm`, antes de `vcall`.
- `indgv`: depois dos passes de CFG e antes de `vm`.

## Parâmetros

- `prob`: probabilidade de selecionar cada candidato.
- `maxSites`: limite de candidatos transformados.
- `level`: nível de intensidade aceito pelo pass.
- `scope=function|module`: escolhe tabela por função ou tabela compartilhada pelo módulo.

Exemplo:

```cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=indbr(level=2),icall(level=2),indgv(level=2)"
)
```

Consulte também o [guia de uso](USER.md) e o [guia de testes](TESTS.md).
