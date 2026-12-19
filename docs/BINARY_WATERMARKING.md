# Binary Watermarking

O Binary Watermarking grava metadados identificáveis diretamente no arquivo executável ou biblioteca já linkada, em uma seção customizada chamada `.xollvm`.

## O que ele faz

- Adiciona um payload binário com magic `XOLW`, versão do formato e JSON canônico.
- Registra projeto, versão do formato e identificador do build.
- Permite verificar posteriormente a marca com a mesma ferramenta.
- Usa `llvm-objcopy` (preferencial) ou um `objcopy` compatível, sem alterar o código-fonte da aplicação.

A seção é compatível com os formatos suportados pela versão de objcopy utilizada (ELF, PE/COFF e Mach-O, conforme o build do LLVM). A matriz de CI valida explicitamente ELF no Linux; os demais formatos só devem ser considerados validados quando houver smoke test próprio no respectivo runner.

## Incorporar a marca

Depois de compilar e linkar o aplicativo:

```bash
python3 utils/binary_watermark.py embed build/libapp.so \
  --id "com.exemplo.app:1.4.2:build-2026-001" \
  --project "MeuAplicativo" --version "1.4.2"
```

No Windows PowerShell:

```powershell
py -3 utils/binary_watermark.py --objcopy "C:\LLVM\bin\llvm-objcopy.exe" embed .\build\app.dll `
  --id "app-1.4.2-build-001" --project "MeuAplicativo" --version "1.4.2"
```

## Verificar a marca

```bash
python3 utils/binary_watermark.py verify build/libapp.so
```

A ferramenta imprime os metadados em JSON e retorna código diferente de zero se a seção estiver ausente, truncada ou inválida.

## Regras e limitações

1. Execute o watermark **depois do link** e antes de assinar/empacotar o artefato.
2. Qualquer alteração posterior no binário pode invalidar uma assinatura externa ou o hash registrado no pipeline; calcule hashes e assine o artefato somente depois da marca.
3. A ferramenta recusa adicionar uma segunda seção em um arquivo já marcado.
4. O watermark é identificador/forense leve, não é criptografia, assinatura digital nem prova inviolável de autoria. Uma pessoa com ferramentas de edição pode remover ou falsificar uma seção customizada.
5. Não coloque segredos, tokens ou chaves privadas no payload.
6. Para prova de origem mais forte, assine o artefato e publique o hash e a atestação em um serviço externo confiável.

## Formato do payload

```text
+----------------------+------------------------------+
| Campo                | Tamanho                      |
+----------------------+------------------------------+
| Magic "XOLW"         | 4 bytes                      |
| Versão do formato    | 2 bytes (little-endian)      |
| Comprimento JSON     | 4 bytes (little-endian)      |
| Metadados            | JSON UTF-8                   |
+----------------------+------------------------------+
```
