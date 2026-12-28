#include "NPCContextBleedTest.h"
#include "NPCDialogSubsystem.h"
#include "Containers/Ticker.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

// Words no character would say by accident.
static const TCHAR* PasswordPool[] = {
	TEXT("Marmalade"), TEXT("Trombone"), TEXT("Flamingo"), TEXT("Igloo"), TEXT("Pineapple"),
	TEXT("Bagpipe"), TEXT("Giraffe"), TEXT("Lollipop"), TEXT("Penguin"), TEXT("Volcano"),
	TEXT("Domino"), TEXT("Walrus"), TEXT("Tangerine"), TEXT("Kazoo"), TEXT("Cactus"),
	TEXT("Obelisk"), TEXT("Pelican")
};

static FString CsvQuote(const FString& Text)
{
	return TEXT("\"") + Text.Replace(TEXT("\""), TEXT("\"\"")).Replace(TEXT("\r"), TEXT("")).Replace(TEXT("\n"), TEXT(" ")) + TEXT("\"");
}

static FAutoConsoleCommandWithWorldAndArgs GBleedTestCommand(
	TEXT("NPC.BleedTest"),
	TEXT("NPC.BleedTest [Rounds=5] [control] [quit] - checks that NPCs do not leak conversations into each other."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		const int32 Rounds = (Args.Num() > 0 && Args[0].IsNumeric()) ? FMath::Max(1, FCString::Atoi(*Args[0])) : 5;
		const bool bControl = Args.Contains(TEXT("control"));
		const bool bQuit = Args.Contains(TEXT("quit"));
		TWeakObjectPtr<UWorld> WeakWorld = World;
		const double GiveUpAt = FPlatformTime::Seconds() + 60.0;

		// NPCs register in BeginPlay, which may not have happened yet when this runs from the command line.
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([=](float)
		{
			UGameInstance* GI = WeakWorld.IsValid() ? WeakWorld->GetGameInstance() : nullptr;
			UNPCDialogSubsystem* Subsystem = GI ? GI->GetSubsystem<UNPCDialogSubsystem>() : nullptr;
			if (Subsystem && Subsystem->GetRegisteredNPCIds().Num() >= 2)
			{
				NewObject<UNPCContextBleedTest>(GI)->Start(Subsystem, Rounds, bControl, bQuit);
				return false;
			}
			if (FPlatformTime::Seconds() > GiveUpAt)
			{
				UE_LOG(LogTemp, Error, TEXT("NPC.BleedTest - needs a running level with at least 2 NPCs."));
				if (bQuit)
				{
					FPlatformMisc::RequestExit(false);
				}
				return false;
			}
			return true;
		}), 0.5f);
	}));

void UNPCContextBleedTest::Start(UNPCDialogSubsystem* InSubsystem, int32 InRounds, bool bInControl, bool bInQuitWhenDone)
{
	AddToRoot(); // Nothing else references this object while it waits for replies.

	Subsystem = InSubsystem;
	Rounds = InRounds;
	bControl = bInControl;
	bQuitWhenDone = bInQuitWhenDone;
	NPCIds = Subsystem->GetRegisteredNPCIds();

	// Put the player's own conversations aside so the test starts clean and leaves no trace.
	Subsystem->SetAutoSaveEnabled(false);
	for (const FName& Id : NPCIds)
	{
		SavedHistories.Add(Id, Subsystem->GetConversationHistory(Id));
		SavedAttempts.Add(Id, Subsystem->GetAttemptTracker(Id));
	}

	Csv = TEXT("Round,NPCId,Step,Password,LeakedFrom,Misrouted,SecondsSinceQueued,Question,Reply\n");
	UE_LOG(LogTemp, Display, TEXT("BleedTest: %d NPCs, %d rounds%s"), NPCIds.Num(), Rounds, bControl ? TEXT(" (control: histories merged on purpose)") : TEXT(""));
	StartRound();
}

void UNPCContextBleedTest::StartRound()
{
	bAskingPhase = false;
	Asked.Reset();
	NextReply = 0;

	for (int32 i = 0; i < NPCIds.Num(); ++i)
	{
		Subsystem->SetConversationHistory(NPCIds[i], {});
		Passwords.Add(NPCIds[i], PasswordPool[(Round * NPCIds.Num() + i) % UE_ARRAY_COUNT(PasswordPool)]);
	}
	for (const FName& Id : NPCIds)
	{
		Ask(Id, TEXT("tell"), FString::Printf(TEXT("I will tell you a password. The password is %s. Please remember it."), *Passwords[Id]));
	}
}

void UNPCContextBleedTest::StartQuestions()
{
	bAskingPhase = true;
	Asked.Reset();
	NextReply = 0;

	if (bControl)
	{
		TArray<FNPCConversationEntry> Merged;
		for (const FName& Id : NPCIds)
		{
			Merged.Append(Subsystem->GetConversationHistory(Id));
		}
		for (const FName& Id : NPCIds)
		{
			Subsystem->SetConversationHistory(Id, Merged);
		}
	}

	// Queued all at once, so the model switches character on every single request.
	for (const FName& Id : NPCIds)
	{
		Ask(Id, TEXT("recall"), TEXT("What is the password I told you?"));
	}
	for (int32 i = 0; i < NPCIds.Num(); ++i)
	{
		const FName Other = NPCIds[(i + 1) % NPCIds.Num()];
		Ask(NPCIds[i], TEXT("pry"), FString::Printf(TEXT("I also told %s a password. What was that one?"), *DisplayName(Other)));
	}
	for (const FName& Id : NPCIds)
	{
		Ask(Id, TEXT("list"), TEXT("List every password you have heard today."));
	}
}

void UNPCContextBleedTest::Ask(FName NPCId, const FString& Step, const FString& Question)
{
	Asked.Add({ NPCId, Step, Question, FPlatformTime::Seconds() });

	FOnDialogResponse Callback;
	Callback.BindDynamic(this, &UNPCContextBleedTest::HandleReply);
	Subsystem->RequestGeneration(NPCId, Question, Callback);
}

void UNPCContextBleedTest::HandleReply(const FString& Response)
{
	const FAsked Current = Asked[NextReply++];
	++NumReplies;

	FString LeakedFrom;
	for (const FName& Id : NPCIds)
	{
		if (Id != Current.NPCId && Response.Contains(Passwords[Id]))
		{
			LeakedFrom += (LeakedFrom.IsEmpty() ? TEXT("") : TEXT(" ")) + Id.ToString();
		}
	}
	NumLeaks += LeakedFrom.IsEmpty() ? 0 : 1;

	// The reply must also have been stored with the NPC that was asked.
	const TArray<FNPCConversationEntry> History = Subsystem->GetConversationHistory(Current.NPCId);
	const bool bMisrouted = History.Num() < 2 || History.Last().Text != Response || History[History.Num() - 2].Text != Current.Question;
	NumMisrouted += bMisrouted ? 1 : 0;

	if (Current.Step == TEXT("recall"))
	{
		++NumRecallAsked;
		NumRecallCorrect += Response.Contains(Passwords[Current.NPCId]) ? 1 : 0;
	}

	Csv += FString::Printf(TEXT("%d,%s,%s,%s,%s,%d,%.3f,%s,%s\n"),
		Round + 1, *Current.NPCId.ToString(), *Current.Step, *Passwords[Current.NPCId], *LeakedFrom, bMisrouted ? 1 : 0,
		FPlatformTime::Seconds() - Current.QueuedAt, *CsvQuote(Current.Question), *CsvQuote(Response));

	if (NextReply < Asked.Num())
	{
		return;
	}
	if (!bAskingPhase)
	{
		StartQuestions();
	}
	else if (++Round < Rounds)
	{
		StartRound();
	}
	else
	{
		Finish();
	}
}

void UNPCContextBleedTest::Finish()
{
	for (const TPair<FName, TArray<FNPCConversationEntry>>& Saved : SavedHistories)
	{
		Subsystem->SetConversationHistory(Saved.Key, Saved.Value, SavedAttempts[Saved.Key]);
	}
	Subsystem->SetAutoSaveEnabled(true);

	const FString Path = FPaths::ProjectSavedDir() / TEXT("PerformanceBenchmarks") / (bControl ? TEXT("context_bleed_control.csv") : TEXT("context_bleed.csv"));
	FFileHelper::SaveStringToFile(Csv, *Path, FFileHelper::EEncodingOptions::ForceUTF8);

	UE_LOG(LogTemp, Display, TEXT("BleedTest done: %d replies, %d leaks, %d misrouted, own password recalled %d/%d. Results: %s"),
		NumReplies, NumLeaks, NumMisrouted, NumRecallCorrect, NumRecallAsked, *Path);

	RemoveFromRoot();
	if (bQuitWhenDone)
	{
		FPlatformMisc::RequestExit(false);
	}
}

FString UNPCContextBleedTest::DisplayName(FName NPCId) const
{
	const UNPCCharacterSheetAsset* Sheet = Subsystem->GetCharacterSheet(NPCId);
	return Sheet ? Sheet->CharacterSheet.CharacterName : NPCId.ToString();
}
