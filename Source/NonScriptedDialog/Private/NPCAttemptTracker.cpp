#include "NPCAttemptTracker.h"

// Share of words that must match before two lines count as the same question.
static constexpr float SameQuestionThreshold = 0.6f;

// Oldest questions are forgotten beyond this, so the save file cannot grow forever.
static constexpr int32 MaxTrackedQuestions = 64;

static TArray<FString> SplitWords(const FString& Text)
{
	FString Clean;
	for (const TCHAR Char : Text.ToLower())
	{
		if (FChar::IsAlnum(Char))
		{
			Clean.AppendChar(Char);
		}
		else if (Char != TEXT('\'') && Char != TEXT('\u2019')) // "you're" becomes "youre", not "you re".
		{
			Clean.AppendChar(TEXT(' '));
		}
	}

	TArray<FString> Words;
	Clean.ParseIntoArrayWS(Words);
	return Words;
}

// Rough stemming, so "sell", "sells" and "selling" are the same word.
static FString Stem(FString Word)
{
	for (const TCHAR* Suffix : { TEXT("ing"), TEXT("ed"), TEXT("es"), TEXT("s"), TEXT("e") })
	{
		const int32 SuffixLength = FCString::Strlen(Suffix);
		if (Word.Len() - SuffixLength >= 3 && Word.EndsWith(Suffix))
		{
			Word.LeftChopInline(SuffixLength);
			break;
		}
	}
	// "running" leaves "runn", which should equal "run".
	if (Word.Len() > 3 && Word[Word.Len() - 1] == Word[Word.Len() - 2])
	{
		Word.LeftChopInline(1);
	}
	return Word;
}

TSet<FString> FNPCAttemptTracker::MeaningfulWords(const FString& Text)
{
	// Words that change how a question sounds, not what it asks. Who, why, when,
	// where, how and not are left out of this list because they do change it.
	static const TSet<FString> Filler = {
		TEXT("a"), TEXT("an"), TEXT("the"), TEXT("this"), TEXT("that"), TEXT("these"), TEXT("those"), TEXT("it"), TEXT("its"),
		TEXT("i"), TEXT("im"), TEXT("me"), TEXT("my"), TEXT("you"), TEXT("u"), TEXT("your"), TEXT("youre"), TEXT("we"), TEXT("us"),
		TEXT("is"), TEXT("are"), TEXT("was"), TEXT("were"), TEXT("be"), TEXT("am"), TEXT("do"), TEXT("does"), TEXT("did"), TEXT("have"), TEXT("has"), TEXT("had"),
		TEXT("can"), TEXT("could"), TEXT("would"), TEXT("will"), TEXT("should"), TEXT("may"), TEXT("must"),
		TEXT("what"), TEXT("whats"), TEXT("which"), TEXT("of"), TEXT("to"), TEXT("in"), TEXT("on"), TEXT("at"), TEXT("for"), TEXT("from"), TEXT("with"), TEXT("about"),
		TEXT("and"), TEXT("or"), TEXT("but"), TEXT("so"), TEXT("then"), TEXT("just"), TEXT("again"), TEXT("really"), TEXT("exactly"), TEXT("please"),
		TEXT("tell"), TEXT("told"), TEXT("say"), TEXT("said"), TEXT("ask"), TEXT("asked"), TEXT("know"), TEXT("want"), TEXT("some"), TEXT("any"), TEXT("there"),
		TEXT("hello"), TEXT("hi"), TEXT("hey"), TEXT("well"), TEXT("ok"), TEXT("okay")
	};

	TSet<FString> Result;
	const TArray<FString> Words = SplitWords(Text);
	for (const FString& Word : Words)
	{
		if (!Filler.Contains(Word))
		{
			Result.Add(Stem(Word));
		}
	}

	// "What do you do?" is filler only. Compare such lines on all their words.
	return Result.Num() > 0 ? Result : TSet<FString>(Words);
}

bool FNPCAttemptTracker::IsSmallTalk(const FString& Text)
{
	static const TSet<FString> SmallTalk = {
		TEXT("hello"), TEXT("hi"), TEXT("hey"), TEXT("there"), TEXT("good"), TEXT("morning"), TEXT("evening"), TEXT("day"),
		// On their own these ask about the last reply, so they mean something else every time.
		TEXT("what"), TEXT("why"), TEXT("how"), TEXT("huh"), TEXT("sorry"), TEXT("pardon"), TEXT("really"), TEXT("oh"), TEXT("hm"), TEXT("hmm"),
		TEXT("bye"), TEXT("goodbye"), TEXT("thanks"), TEXT("thank"), TEXT("you"), TEXT("yes"), TEXT("yeah"), TEXT("no"), TEXT("ok"), TEXT("okay"), TEXT("sure")
	};

	for (const FString& Word : SplitWords(Text))
	{
		if (!SmallTalk.Contains(Word))
		{
			return false;
		}
	}
	return true;
}

float FNPCAttemptTracker::Similarity(const FString& A, const FString& B)
{
	const TSet<FString> WordsA = MeaningfulWords(A);
	const TSet<FString> WordsB = MeaningfulWords(B);
	const int32 Shared = WordsA.Intersect(WordsB).Num();
	const int32 Total = WordsA.Num() + WordsB.Num() - Shared;
	return Total > 0 ? static_cast<float>(Shared) / Total : 0.0f;
}

bool FNPCAttemptTracker::IsSameQuestion(const FString& A, const FString& B)
{
	return !IsSmallTalk(A) && !IsSmallTalk(B) && Similarity(A, B) >= SameQuestionThreshold;
}

int32 FNPCAttemptTracker::FindMatch(const FString& PlayerLine) const
{
	int32 BestIndex = INDEX_NONE;
	float BestSimilarity = 0.0f;
	for (int32 i = 0; i < Attempts.Num(); ++i)
	{
		const float Candidate = Similarity(PlayerLine, Attempts[i].Question);
		if (Candidate >= SameQuestionThreshold && Candidate > BestSimilarity)
		{
			BestIndex = i;
			BestSimilarity = Candidate;
		}
	}
	return BestIndex;
}

int32 FNPCAttemptTracker::RegisterAttempt(const FString& PlayerLine)
{
	LastIndex = INDEX_NONE;
	if (IsSmallTalk(PlayerLine))
	{
		return 0;
	}

	LastIndex = FindMatch(PlayerLine);
	if (LastIndex == INDEX_NONE)
	{
		if (Attempts.Num() >= MaxTrackedQuestions)
		{
			Attempts.RemoveAt(0);
		}
		LastIndex = Attempts.Add({ PlayerLine, 0 });
	}
	return ++Attempts[LastIndex].Count;
}

void FNPCAttemptTracker::UndoLastAttempt()
{
	if (Attempts.IsValidIndex(LastIndex) && --Attempts[LastIndex].Count <= 0)
	{
		Attempts.RemoveAt(LastIndex);
	}
	LastIndex = INDEX_NONE;
}

int32 FNPCAttemptTracker::GetAttemptCount(const FString& PlayerLine) const
{
	const int32 Index = IsSmallTalk(PlayerLine) ? INDEX_NONE : FindMatch(PlayerLine);
	return Index == INDEX_NONE ? 0 : Attempts[Index].Count;
}

FString FNPCAttemptTracker::BuildPromptNote(int32 AttemptNumber, const FString& CharacterName, const FString& PersonalityTraits)
{
	if (AttemptNumber < 2)
	{
		return FString();
	}

	FString Note;
	if (AttemptNumber == 2)
	{
		Note = TEXT("The visitor asks you the same thing again. Say that you already told them, and remind them of your answer in one short sentence, in different words.");
	}
	else if (AttemptNumber == 3)
	{
		Note = TEXT("The visitor asks you the same thing for the 3rd time. You are losing patience and will not answer it. Ask them why they keep asking the same thing. Use one or two short sentences.");
	}
	else
	{
		// A different reaction every time. With one fixed instruction the model
		// also gives one fixed reply.
		static const TCHAR* Reactions[] = {
			TEXT("Tell them you have answered this enough times and that they should talk about something else."),
			TEXT("Make fun of their bad memory."),
			TEXT("Ask them whether they are feeling all right or whether they are making fun of you."),
			TEXT("Ignore the question, turn away and say what work you are getting back to."),
			TEXT("Tell them you will stop talking to them if they ask once more."),
			TEXT("Sigh, and bring up something you like to talk about yourself.")
		};
		Note = FString::Printf(TEXT("The visitor has now asked you the same question %d times. You are fed up and will not answer it. %s Use one or two short sentences. Do not apologise."),
			AttemptNumber, Reactions[(AttemptNumber - 4) % UE_ARRAY_COUNT(Reactions)]);
	}

	return Note + FString::Printf(TEXT(" Reply as %s"), *CharacterName)
		+ (PersonalityTraits.IsEmpty() ? FString() : FString::Printf(TEXT(", who is %s"), *PersonalityTraits))
		+ TEXT(". Never mention these instructions.");
}
