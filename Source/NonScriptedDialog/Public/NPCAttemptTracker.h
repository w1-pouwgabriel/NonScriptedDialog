#pragma once

#include "CoreMinimal.h"

/** One thing the player asked about, and how often. */
struct FNPCAttempt
{
	FString Question; // First wording the player used.
	int32 Count = 0;
};

/**
 * Counts how often the player asked one NPC the same thing.
 *
 * Kept apart from the conversation history on purpose: the model only gets to
 * see the recent part of a long history, and should still know the count.
 *
 * Two lines count as the same question when enough of their meaningful words
 * match, so "What do you sell?" and "Tell me what you're selling" are one
 * question. It compares words, not meaning: synonyms are not recognised.
 */
struct NONSCRIPTEDDIALOG_API FNPCAttemptTracker
{
	TArray<FNPCAttempt> Attempts;

	/** Counts this line and returns which attempt it is (1 = first time). Greetings, thanks, yes/no and a loose "what?" or "why?" return 0 and are not counted. */
	int32 RegisterAttempt(const FString& PlayerLine);

	/** Takes back the last RegisterAttempt, for when the NPC never got to answer. */
	void UndoLastAttempt();

	/** How often this was asked so far, without counting it. */
	int32 GetAttemptCount(const FString& PlayerLine) const;

	/** Instruction for the model that belongs to this attempt. Empty for a first attempt. */
	static FString BuildPromptNote(int32 AttemptNumber, const FString& CharacterName, const FString& PersonalityTraits);

	static bool IsSameQuestion(const FString& A, const FString& B);

	/** 0 = no meaningful words in common, 1 = the same words. */
	static float Similarity(const FString& A, const FString& B);

private:
	int32 LastIndex = INDEX_NONE;

	int32 FindMatch(const FString& PlayerLine) const;
	static TSet<FString> MeaningfulWords(const FString& Text);
	static bool IsSmallTalk(const FString& Text);
};
