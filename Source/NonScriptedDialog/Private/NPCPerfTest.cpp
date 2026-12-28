#include "NPCPerfTest.h"
#include "NPCActor.h"
#include "NPCDialogComponent.h"
#include "NPCDialogSubsystem.h"
#include "LlamaSubsystem.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RHI.h"
#include "UnrealClient.h"

static const TCHAR* PerfQuestions[] = {
	TEXT("How did you end up in this village?"),
	TEXT("What is the best thing about your job?"),
	TEXT("Who should I talk to if I need help?"),
	TEXT("Is it dangerous to travel at night?"),
	TEXT("What are you most afraid of?")
};

static double Average(const TArray<double>& Values)
{
	double Sum = 0.0;
	for (const double Value : Values)
	{
		Sum += Value;
	}
	return Values.Num() > 0 ? Sum / Values.Num() : 0.0;
}

static FAutoConsoleCommandWithWorldAndArgs GPerfTestCommand(
	TEXT("NPC.PerfTest"),
	TEXT("NPC.PerfTest [Repeats=3] [MaxFps=0] [quit] - compares frame rate and reply times of one NPC with all of them."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic([](const TArray<FString>& Args, UWorld* World)
	{
		const int32 Repeats = (Args.Num() > 0 && Args[0].IsNumeric()) ? FMath::Max(1, FCString::Atoi(*Args[0])) : 3;
		const int32 MaxFps = (Args.Num() > 1 && Args[1].IsNumeric()) ? FMath::Max(0, FCString::Atoi(*Args[1])) : 0;
		const bool bQuit = Args.Contains(TEXT("quit"));
		TWeakObjectPtr<UWorld> WeakWorld = World;
		const double GiveUpAt = FPlatformTime::Seconds() + 60.0;

		// NPCs register in BeginPlay, which may not have happened yet when this runs from the command line.
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([=](float)
		{
			UGameInstance* GI = WeakWorld.IsValid() ? WeakWorld->GetGameInstance() : nullptr;
			UNPCDialogSubsystem* Subsystem = GI ? GI->GetSubsystem<UNPCDialogSubsystem>() : nullptr;
			if (Subsystem && Subsystem->GetRegisteredNPCIds().Num() >= 2 && WeakWorld->GetFirstPlayerController())
			{
				NewObject<UNPCPerfTest>(GI)->Start(Subsystem, WeakWorld.Get(), Repeats, MaxFps, bQuit);
				return false;
			}
			if (FPlatformTime::Seconds() > GiveUpAt)
			{
				UE_LOG(LogTemp, Error, TEXT("NPC.PerfTest - needs a running level with at least 2 NPCs."));
				if (bQuit)
				{
					FPlatformMisc::RequestExit(false);
				}
				return false;
			}
			return true;
		}), 0.5f);
	}));

void UNPCPerfTest::Start(UNPCDialogSubsystem* InSubsystem, UWorld* World, int32 InRepeats, int32 InMaxFps, bool bInQuitWhenDone)
{
	AddToRoot(); // Nothing else references this object while it runs.

	Subsystem = InSubsystem;
	Repeats = InRepeats;
	MaxFps = InMaxFps;
	bQuitWhenDone = bInQuitWhenDone;

	FBox Bounds(ForceInit);
	for (TActorIterator<ANPCActor> It(World); It; ++It)
	{
		NPCs.Add(*It);
		NPCIds.Add(It->DialogComponent->NPCId);
		Bounds += It->GetActorLocation();
	}

	// Put the player's own conversations aside so the test leaves no trace.
	Subsystem->SetAutoSaveEnabled(false);
	Subsystem->SetAttemptReactionsEnabled(false); // Would make later replies shorter than earlier ones.
	for (const FName& Id : NPCIds)
	{
		SavedHistories.Add(Id, Subsystem->GetConversationHistory(Id));
		SavedAttempts.Add(Id, Subsystem->GetAttemptTracker(Id));
	}
	Subsystem->OnNPCTokenStreamed.AddDynamic(this, &UNPCPerfTest::HandleToken);

	// Same view every time, with every NPC on screen.
	const float Radius = FMath::Max(500.0f, Bounds.GetExtent().Size2D());
	const FVector From = Bounds.GetCenter() + FVector(-1.6f * Radius, 0.0f, 0.9f * Radius);
	ACameraActor* Camera = World->SpawnActor<ACameraActor>(From, (Bounds.GetCenter() - From).Rotation());
	Camera->GetCameraComponent()->bConstrainAspectRatio = false;
	World->GetFirstPlayerController()->SetViewTarget(Camera);

	// The engine's own smoothing would hide the differences this test looks for.
	bOldSmoothFrameRate = GEngine->bSmoothFrameRate;
	OldMaxFps = GEngine->GetMaxFPS();
	GEngine->bSmoothFrameRate = false;
	GEngine->SetMaxFPS(CooldownFps);
	if (IConsoleVariable* VSync = IConsoleManager::Get().FindConsoleVariable(TEXT("r.VSync")))
	{
		VSync->Set(0, ECVF_SetByConsole);
	}

	Csv = TEXT("Repeat,Scenario,NPCsInView,Talking,Frames,Seconds,AverageFps,OnePercentLowFps,WorstFrameMs,Replies,AverageFirstWordSeconds,AverageReplySeconds,LongestReplySeconds\n");
	PhaseStart = FPlatformTime::Seconds();
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &UNPCPerfTest::Tick));
}

FString UNPCPerfTest::ScenarioName(int32 InScenario) const
{
	return FString::Printf(TEXT("%d NPC%s %s"), NumActive(InScenario), NumActive(InScenario) == 1 ? TEXT("") : TEXT("s"), IsTalking(InScenario) ? TEXT("talking") : TEXT("silent"));
}

bool UNPCPerfTest::Tick(float)
{
	const double Now = FPlatformTime::Seconds();
	const double FrameSeconds = Now - LastFrame; // Measured here, because the engine clamps and smooths its own delta time.
	LastFrame = Now;

	switch (Phase)
	{
	case EPhase::WaitForModel:
	{
		// The extra seconds let shaders and textures finish loading as well.
		if (!bTookScreenshot && Now - PhaseStart > 7.0)
		{
			bTookScreenshot = true; // Well before measuring starts, because saving it causes a hitch.
			FScreenshotRequest::RequestScreenshot(FPaths::ProjectSavedDir() / TEXT("PerformanceBenchmarks/perf_test_view.png"), false, false);
		}
		ULlamaSubsystem* Llama = GEngine->GetEngineSubsystem<ULlamaSubsystem>();
		if (Llama && Llama->IsModelLoaded() && Now - PhaseStart > 10.0)
		{
			const FString Hardware = DescribeHardware();
			UE_LOG(LogTemp, Display, TEXT("PerfTest hardware:\n%s"), *Hardware);
			FFileHelper::SaveStringToFile(Hardware, *(FPaths::ProjectSavedDir() / TEXT("PerformanceBenchmarks/perf_test_hardware.txt")), FFileHelper::EEncodingOptions::ForceUTF8);
			StartCooldown();
		}
		break;
	}
	case EPhase::Cooldown:
		if (Now - PhaseStart > CooldownSeconds)
		{
			StartScenario();
		}
		break;
	case EPhase::Settle:
		if (Now - PhaseStart > SettleSeconds)
		{
			FrameTimes.Reset();
			Current = FSample();
			Phase = EPhase::Measure;
			PhaseStart = Now;
		}
		break;
	case EPhase::Measure:
		FrameTimes.Add(FrameSeconds);
		if (Now - PhaseStart > MeasureSeconds)
		{
			FinishMeasuring();
			Phase = EPhase::Drain;
		}
		break;
	case EPhase::Drain:
		// Leftover replies would otherwise be counted in the next scenario.
		if (Pending.Num() == 0)
		{
			if (++Position == NumScenarios)
			{
				Position = 0;
				if (++Repeat == Repeats)
				{
					Finish();
					return false;
				}
			}
			StartCooldown();
		}
		break;
	}
	return true;
}

void UNPCPerfTest::StartCooldown()
{
	Phase = EPhase::Cooldown;
	PhaseStart = FPlatformTime::Seconds();
	GEngine->SetMaxFPS(CooldownFps);
}

void UNPCPerfTest::StartScenario()
{
	GEngine->SetMaxFPS(MaxFps);
	Phase = EPhase::Settle;
	PhaseStart = FPlatformTime::Seconds();

	const int32 Active = NumActive(Scenario());
	for (int32 i = 0; i < NPCs.Num(); ++i)
	{
		NPCs[i]->SetActorHiddenInGame(i >= Active);
	}
	if (IsTalking(Scenario()))
	{
		for (int32 i = 0; i < Active; ++i)
		{
			Ask(NPCIds[i]);
		}
	}
}

void UNPCPerfTest::Ask(FName NPCId)
{
	// Empty history, so every request is about the same amount of work.
	Subsystem->SetConversationHistory(NPCId, {});
	Pending.Add({ NPCId, FPlatformTime::Seconds() });

	FOnDialogResponse Callback;
	Callback.BindDynamic(this, &UNPCPerfTest::HandleReply);
	Subsystem->RequestGeneration(NPCId, PerfQuestions[QuestionIndex++ % UE_ARRAY_COUNT(PerfQuestions)], Callback);
}

void UNPCPerfTest::HandleToken(FName NPCId, const FString& Token)
{
	if (Pending.Num() > 0 && !Pending[0].bGotFirstWord)
	{
		Pending[0].bGotFirstWord = true;
		if (Phase == EPhase::Measure)
		{
			Current.FirstWordWaits.Add(FPlatformTime::Seconds() - Pending[0].At);
		}
	}
}

void UNPCPerfTest::HandleReply(const FString& Response)
{
	const FAsked Done = Pending[0];
	Pending.RemoveAt(0);

	if (Phase == EPhase::Measure)
	{
		Current.ReplyWaits.Add(FPlatformTime::Seconds() - Done.At);
	}
	if (Phase == EPhase::Settle || Phase == EPhase::Measure)
	{
		Ask(Done.NPCId);
	}
}

void UNPCPerfTest::FinishMeasuring()
{
	FrameTimes.Sort(TGreater<double>());
	Current.Frames = FrameTimes.Num();
	for (const double Time : FrameTimes)
	{
		Current.Seconds += Time;
	}

	// 1% low: the frame rate during the slowest 1% of frames.
	const int32 NumSlow = FMath::Max(1, FrameTimes.Num() / 100);
	double SlowSeconds = 0.0;
	for (int32 i = 0; i < NumSlow; ++i)
	{
		SlowSeconds += FrameTimes[i];
	}
	Current.OnePercentLowFps = NumSlow / SlowSeconds;
	Current.WorstFrameMs = FrameTimes[0] * 1000.0;

	Samples[Scenario()].Add(Current);
	Csv += FString::Printf(TEXT("%d,%s,%d,%d,%d,%.2f,%.1f,%.1f,%.1f,%d,%.2f,%.2f,%.2f\n"),
		Repeat + 1, *ScenarioName(Scenario()), NumActive(Scenario()), IsTalking(Scenario()) ? 1 : 0,
		Current.Frames, Current.Seconds, Current.Frames / Current.Seconds, Current.OnePercentLowFps, Current.WorstFrameMs,
		Current.ReplyWaits.Num(), Average(Current.FirstWordWaits), Average(Current.ReplyWaits),
		Current.ReplyWaits.Num() > 0 ? FMath::Max(Current.ReplyWaits) : 0.0);
}

FString UNPCPerfTest::DescribeHardware() const
{
	const FPlatformMemoryConstants& Memory = FPlatformMemory::GetConstants();
	FString OsVersion, OsSubVersion;
	FPlatformMisc::GetOSVersions(OsVersion, OsSubVersion);
	const FIntPoint Size = GEngine->GameViewport && GEngine->GameViewport->Viewport ? GEngine->GameViewport->Viewport->GetSizeXY() : FIntPoint::ZeroValue;
	ULlamaSubsystem* Llama = GEngine->GetEngineSubsystem<ULlamaSubsystem>();

	FString Text;
	Text += FString::Printf(TEXT("Date: %s\n"), *FDateTime::Now().ToString());
	Text += FString::Printf(TEXT("CPU: %s (%d cores, %d threads)\n"), *FPlatformMisc::GetCPUBrand().TrimStartAndEnd(), FPlatformMisc::NumberOfCores(), FPlatformMisc::NumberOfCoresIncludingHyperthreads());
	Text += FString::Printf(TEXT("GPU used for rendering: %s, driver %s\n"), *GRHIAdapterName, *GRHIAdapterUserDriverVersion);
	Text += FString::Printf(TEXT("RAM: %.0f GB\n"), Memory.TotalPhysical / (1024.0 * 1024.0 * 1024.0));
	Text += FString::Printf(TEXT("OS: %s %s\n"), *OsVersion, *OsSubVersion);
	Text += FString::Printf(TEXT("Resolution: %d x %d\n"), Size.X, Size.Y);
	Text += FString::Printf(TEXT("Build: %s\n"), LexToString(FApp::GetBuildConfiguration()));
	Text += FString::Printf(TEXT("Model: %s\n"), Llama ? *Llama->ModelParams.PathToModel : TEXT("none"));
	return Text;
}

void UNPCPerfTest::Finish()
{
	Subsystem->OnNPCTokenStreamed.RemoveDynamic(this, &UNPCPerfTest::HandleToken);
	for (const TPair<FName, TArray<FNPCConversationEntry>>& Saved : SavedHistories)
	{
		Subsystem->SetConversationHistory(Saved.Key, Saved.Value, SavedAttempts[Saved.Key]);
	}
	Subsystem->SetAttemptReactionsEnabled(true);
	Subsystem->SetAutoSaveEnabled(true);
	GEngine->bSmoothFrameRate = bOldSmoothFrameRate;
	GEngine->SetMaxFPS(OldMaxFps);
	for (ANPCActor* NPC : NPCs)
	{
		NPC->SetActorHiddenInGame(false);
	}
	if (APlayerController* Player = NPCs[0]->GetWorld()->GetFirstPlayerController())
	{
		Player->SetViewTarget(Player->GetPawn());
	}

	const FString Path = FPaths::ProjectSavedDir() / TEXT("PerformanceBenchmarks") / (MaxFps > 0 ? FString::Printf(TEXT("perf_test_%dfps.csv"), MaxFps) : FString(TEXT("perf_test.csv")));
	FFileHelper::SaveStringToFile(Csv, *Path, FFileHelper::EEncodingOptions::ForceUTF8);

	for (int32 i = 0; i < NumScenarios; ++i)
	{
		double Fps = 0.0, Low = 0.0, Worst = 0.0;
		TArray<double> Replies, FirstWords;
		for (const FSample& Sample : Samples[i])
		{
			Fps += Sample.Frames / Sample.Seconds / Samples[i].Num();
			Low += Sample.OnePercentLowFps / Samples[i].Num();
			Worst = FMath::Max(Worst, Sample.WorstFrameMs);
			Replies.Append(Sample.ReplyWaits);
			FirstWords.Append(Sample.FirstWordWaits);
		}
		UE_LOG(LogTemp, Display, TEXT("PerfTest %s: %.1f fps average, %.1f fps 1%% low, worst frame %.0f ms, %d replies, first word after %.2f s, full reply after %.2f s"),
			*ScenarioName(i), Fps, Low, Worst, Replies.Num(), Average(FirstWords), Average(Replies));
	}
	UE_LOG(LogTemp, Display, TEXT("PerfTest done. Results: %s"), *Path);

	RemoveFromRoot();
	if (bQuitWhenDone)
	{
		FPlatformMisc::RequestExit(false);
	}
}
