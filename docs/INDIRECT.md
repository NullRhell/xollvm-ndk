# Passes indiretos: `indbr`, `icall` e `indgv`

O recurso **Indirect Call** é disponibilizado pelo passe `icall` e pelos aliases `callhiding`, `call-hiding` e `callhide`. Por padrão, ele usa um resolver runtime privado por função, com despacho por ID e cache atômico opcional. `mode=table` mantém a tabela legada de offsets relativos codificados; `mode=dual` divide esses offsets em duas shares XOR armazenadas em globals privadas separadas. `mode=polymorphic` usa um resolver privado cuja topologia é escolhida por função entre cadeia de comparações com ordem de destinos permutada e árvore binária de faixas de IDs. `mode=percallsite` cria uma tabela de um único destino, chave e inicializador independentes para cada call site. A configuração é independente por função, por meio da anotação `obf:`.

`indbr` e `indgv` continuam usando tabelas de endereços. Os três passes têm escopos próprios; não compartilham necessariamente a mesma implementação nem os mesmos parâmetros.

## Compatibilidade com PIC e Android

A tabela usada por `mode=table` é uma variável global privada do tipo `[N x i64]`, inicializada com `zeroinitializer` e preenchida por uma função inicializadora. O modo padrão `mode=resolver` não usa essa tabela: cria um resolver privado por função com um `switch` sobre IDs compactos. `mode=polymorphic` também usa um resolver, mas sem `switch`: cada ID é comparado numa cadeia de branches condicionais cuja ordem é embaralhada por função.

A tabela legada usa:

```text
enc = (ptrtoint(target) - ptrtoint(table)) xor key
```

O modo dual-share armazena o mesmo valor relativo em duas partes:

```text
shareA = mask(slot)
shareB = (ptrtoint(target) - ptrtoint(table)) xor key xor shareA
offset = shareA xor shareB xor key
target = table + offset
```

Cada share fica em um global separado com `zeroinitializer`; o inicializador preenche ambas em runtime. O call site faz dois loads voláteis antes da reconstrução. O modo dual-share é limitado a `scope=function` nesta versão e aumenta memória/leitura por chamada em comparação com a tabela simples. Ele não é criptografia forte e não elimina o símbolo do grafo de dependências.

## Resolver polimórfico

`mode=polymorphic` cria um resolver privado por função, mas usa uma topologia diferente do `switch` de `mode=resolver`: por função, escolhe entre uma cadeia `icmp eq` + `br` com IDs permutados ou uma árvore binária de faixas com `icmp uge` + `br`. Os IDs passados pelos call sites continuam associados aos destinos corretos. Isso muda a estrutura do despacho, não a visibilidade dos símbolos dos destinos. O parâmetro `cache` não se aplica a este modo. O custo de busca é linear no número de destinos, portanto pode ser mais caro que o resolver com `switch` em funções com muitos destinos.

## Decodificação por call site

`mode=percallsite` cria, para cada chamada selecionada, uma tabela privada de um slot, uma chave aleatória própria e uma função inicializadora/guard próprios. Call sites que chamam a mesma função não compartilham o slot nem a chave. A decodificação acontece no próprio call site, com load volátil, XOR e reconstrução do endereço relativo. Isso aumenta o número de globals, inicializadores e chamadas de inicialização; é uma opção de diversidade estrutural, não uma opção de baixo overhead. `cache` e `scope=module` não se aplicam; o modo exige `scope=function`.

A tabela possui um estado de inicialização:

- `0`: ainda não inicializada;
- `1`: uma thread assumiu a inicialização;
- `2`: inicialização concluída.

O caminho de inicialização usa compare-exchange e operações atômicas acquire/release. As threads concorrentes aguardam a publicação do estado concluído. Os acessos `volatile` aos slots não são usados como mecanismo de sincronização.

> **Validação pendente:** a implementação do protocolo atômico precisa ser compilada e exercitada em testes concorrentes nas arquiteturas suportadas. A presença das instruções atômicas no LLVM IR, isoladamente, não prova ausência de condições de corrida em execução.

O endereço relativo é calculado em tempo de execução, permitindo que a tabela acompanhe o endereço efetivo do módulo após ASLR. A compatibilidade final com cada ABI deve ser confirmada por build e inspeção do ELF gerado.

## Runtime resolver do `icall`

O modo padrão é `mode=resolver`. Para cada função anotada, o pass cria:

- um resolver privado que recebe um ID e retorna o endereço do destino;
- um mapa de IDs local à função;
- por padrão, um cache privado por destino, inicializado em zero e acessado com load `acquire` e store `release`.

Em cache hit, o resolver retorna o ponteiro armazenado. Em cache miss, o `switch` seleciona o destino e publica o ponteiro. Misses concorrentes para o mesmo ID podem publicar o mesmo endereço imutável usando operações atômicas. `cache=0` desativa o cache e executa o `switch` em todas as chamadas.

O resolver não mascara símbolos importados: as referências aos destinos continuam presentes no código gerado. Por compatibilidade com Android e para manter o grafo de dependências auditável, chamadas a declarações externas são ignoradas por padrão (`external=skip`). `external=include` apenas as encaminha pelo modo de indireção selecionado; não remove o símbolo importado nem substitui a resolução do linker por `dlopen`/`dlsym`.

`mode=resolver`, `mode=dual`, `mode=polymorphic` e `mode=percallsite` exigem `scope=function`. Para uma tabela compartilhada por módulo, selecione explicitamente `mode=table,scope=module`.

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
- `icall`: depois de `flattening` e `vm`, antes de `vcall`. O modo `resolver` é privado por função; `mode=table` pode usar `scope=module`.
- `indgv`: depois dos passes de CFG e antes de `vm`.

## Parâmetros

- `prob`: probabilidade de selecionar cada candidato.
- `maxSites`: limite de candidatos transformados.
- `level`: nível de intensidade aceito pelo pass.
- `scope=function|module`: o modo `table` aceita tabela por função ou compartilhada; `resolver`, `dual`, `polymorphic` e `percallsite` exigem função.
- `mode=resolver|table|dual|polymorphic|percallsite`: switch com resolver (padrão), tabela relativa legada, tabela dual-share, resolver de cadeia de branches permutada ou tabela/chave/decodificação independente por call site.
- `cache=0|1`: habilita/desabilita o cache atômico de `mode=resolver` (padrão `1`); ignorado pelos outros modos.
- `external=skip|include`: chamadas a declarações externas permanecem diretas por padrão.

Exemplo:

```cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=indbr(level=2),icall(level=2),indgv(level=2)"
)
```

Consulte também o [guia de uso](USER.md) e o [guia de testes](TESTS.md).
