# Binary Watermarking do Archaic

O Archaic oferece três tipos complementares de watermark. Eles têm objetivos e momentos de aplicação diferentes.

## 1. Watermark visível no código compilado (estilo Obfusheader.h)

Este modo é executado pelo passe de módulo LLVM e grava uma mensagem ASCII diretamente no LLVM IR e no binário gerado. A marca fica em uma seção de dados própria e é referenciada por uma cadeia preservada:

1. Um global privado contém o texto.
2. Uma função âncora noinline faz uma leitura volatile de um byte da mensagem.
3. Um construtor de módulo chama a função âncora na inicialização.
4. llvm.compiler.used mantém os artefatos visíveis ao otimizador do LLVM.

Isso deixa a string pesquisável em ferramentas como strings, IDA e Ghidra, e cria uma referência de código para a mensagem. O custo em runtime é pequeno, mas não é zero: uma chamada e uma leitura de byte na inicialização do módulo.

### Ativar com opt

```bash
opt -load-pass-plugin=Obfuscator.so -passes=obfuscation \
  -obf-watermark="ARCHAIC | MeuProduto | Build 2026-001" \
  -S input.ll -o output.ll
clang output.ll -O2 -o app
```

### Ativar com Clang

```bash
clang app.cpp -O2 \
  -mllvm -enable-obfuscation \
  -mllvm -obf-watermark="ARCHAIC | MeuProduto | Build 2026-001" \
  -o app
```

Para ASCII art, passe uma string com quebras de linha reais, conforme o escape aceito pelo shell. O valor aceita até 4096 bytes ASCII imprimíveis, além de tabulações e quebras de linha. A opção vazia desativa o recurso. O watermark é adicionado mesmo que nenhuma função tenha anotação obf:, desde que o passe de módulo obfuscation seja executado.

### Seções por formato

- ELF: .rodata.archwm
- PE/COFF: .rdata$archwm
- Mach-O: __DATA,__archwm

### Limitações

- A marca é identificável e pode ser extraída; não é criptografia.
- O construtor executa na inicialização do módulo e introduz custo mínimo.
- Ferramentas de pós-linkagem podem remover a seção ou o construtor.
- A marca pode ser falsificada. Não prova autoria nem integridade.
- Não inclua segredos, tokens ou chaves privadas.

## 2. Watermark por função (`obf: watermark`)

Além da marca de módulo, uma função pode receber a sua própria string em claro.
O pass `watermark` corre no fim do pipeline da função e planta um store volatile
do ponteiro da string num slot local. No IDA/Ghidra isso aparece no pseudocódigo
da função e nas xrefs da string.

```c
__attribute__((annotate("obf: watermark(text=\"Protected by Yan\")")))
int licensed(int key) { return key ^ 0x51; }

__attribute__((annotate("obf: watermark")))
int licensed_default(int key) { return key + 1; }
```

```bash
clang app.c -O2 \
  -mllvm -enable-obfuscation \
  -mllvm -obf-watermark="ARCHAIC | MeuProduto | Build 2026-001" \
  -o app
```

- `obf: watermark(text=...)` (aliases `msg=` / `value=`) define o texto da função.
- `obf: watermark` herda `-obf-watermark`.
- `-obf-default='watermark'` aplica a âncora a todas as funções elegíveis.
- Sem texto na anotação e sem `-obf-watermark`, o pass avisa e ignora a função.
- `strenc` e `indgv` não cifram nem indirecionam o global da marca.
- Funções sem a anotação não recebem a âncora por função.

A marca de módulo (`-obf-watermark` sozinho) continua a funcionar como antes.

## 3. Watermark forense pós-link (.xollvm)

O modo pós-link grava metadados estruturados no executável ou biblioteca, em uma seção .xollvm. Ele não adiciona código que execute no aplicativo.

### Incorporar

```bash
python3 utils/binary_watermark.py embed build/libapp.so \
  --id "com.exemplo.app:1.4.2:build-2026-001" \
  --project "MeuAplicativo" --version "1.4.2"
```

### Verificar

```bash
python3 utils/binary_watermark.py verify build/libapp.so
```

O payload contém o magic XOLW, versão do formato e JSON UTF-8. A ferramenta usa llvm-objcopy preferencialmente.

## Qual devo usar?

| Necessidade | Modo indicado |
|---|---|
| Mensagem/ASCII art visível em strings e decompiladores | -obf-watermark |
| Texto em claro no pseudocódigo/xrefs de uma função | obf: watermark |
| Identificador estruturado de projeto/build | binary_watermark.py |
| Marca sem código executável no app | Pós-link .xollvm |
| Marca referenciada por código no decompilador | Watermark LLVM / obf: watermark |

Para maior rastreabilidade, os dois podem ser usados juntos. Aplique o watermark pós-link antes de assinar e calcular o hash final. Assinatura digital e atestação externa continuam necessárias para comprovar origem e integridade.