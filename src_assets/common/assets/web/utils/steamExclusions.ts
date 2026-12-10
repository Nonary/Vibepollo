type SteamExclusion = { id: string; name: string };

export function buildSteamExclusions(
  draftIds: ReadonlySet<string>,
  saved: readonly SteamExclusion[],
  catalogName: (id: string) => string | undefined,
): SteamExclusion[] {
  const savedNames = new Map(saved.map(({ id, name }) => [id, name]));
  return [...draftIds]
    .map((id) => ({ id, name: catalogName(id) ?? savedNames.get(id) ?? '' }))
    .sort((left, right) => left.name.localeCompare(right.name) || left.id.localeCompare(right.id));
}
