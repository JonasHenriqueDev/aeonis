#pragma once
// Nomes dos arquivos de vídeo, vídeos "salvos" (★, protegidos) e o limite de armazenamento.

#include <QString>
#include <QStringList>

namespace aeonis::Clips {

QString sanitize(const QString &s);
/// <pasta>\<Jogo>\<Jogo>_aaaa-MM-dd_HH-mm-ss_<rótulo>.mp4 (sem sobrescrever).
QString newPath(const QString &outputDir, const QString &game, const QString &label);

/// Vídeos salvos nunca são apagados pelo limite de armazenamento (lista em saved.json).
bool isSaved(const QString &path);
void setSaved(const QStringList &paths, bool value);

/// Apaga de vez (sem Lixeira) os vídeos não salvos mais antigos até
/// eles ocuparem no máximo `maxGb`. Nunca remove o mais recente. Devolve quantos foram removidos.
/// Os salvos são a união do saved.json com a cópia `.aeonis-saved.json` da pasta de vídeos (as duas são
/// sincronizadas aqui). Com qualquer uma delas ilegível, não remove nada.
int enforceQuota(const QString &outputDir, double maxGb);
/// Esquece a lista carregada: a próxima consulta relê o saved.json (testes).
void reloadSaved();
/// Tamanho dos vídeos não salvos (o que conta para o limite).
/// Nome no padrão do Aeonis ("jogo_2026-01-31_22-15-00_rótulo"). Só esses vídeos entram no limite.
bool isOurs(const QString &fileName);
qint64 unsavedBytes(const QString &outputDir);
/// Apaga os "*.mp4.part" deixados por um remux interrompido (app fechado à força, queda de energia).
/// Chame só quando nenhum remux estiver rodando. Devolve quantos bytes liberou.
qint64 removePartials(const QString &outputDir);

} // namespace aeonis::Clips
