#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "UObject/Object.h"
#include "NPCDialogTypes.h"
#include "NPCAttemptTracker.h"
#include "NPCPerfTest.generated.h"

class ANPCActor;
class UNPCDialogSubsystem;

/**
 * Measures frame rate and reply times with one NPC and with five.
 *
 * Console: NPC.PerfTest [Repeats=3] [MaxFps=0] [quit]   (0 = no frame rate limit)
 *
 * Four scenarios: one or all NPCs in view, each both silent and talking.
 * Comparing silent with talking gives the cost of the language model, comparing
 * one with all silent NPCs gives the cost of drawing them. "Talking" is the
 * worst case: every NPC gets a new question as soon as it has answered.
 * The scenario order shifts every repeat, so any drift is spread evenly.
 *
 * The game idles before every scenario. Without that pause a laptop GPU heats up
 * until it lowers its own clock speed, and later scenarios look slower than they are.
 *
 * Results: Saved/PerformanceBenchmarks/perf_test.csv (or perf_test_<MaxFps>fps.csv) and perf_test_hardware.txt
 */
UCLASS()
class NONSCRIPTEDDIALOG_API UNPCPerfTest : public UObject
{
	GENERATED_BODY()

public:
	void Start(UNPCDialogSubsystem* InSubsystem, UWorld* World, int32 InRepeats, int32 InMaxFps, bool bInQuitWhenDone);

private:
	static constexpr int32 NumScenarios = 4;
	static constexpr double SettleSeconds = 2.0;
	static constexpr double MeasureSeconds = 8.0;
	static constexpr double CooldownSeconds = 10.0;
	static constexpr float CooldownFps = 10.0f;

	struct FSample
	{
		int32 Frames = 0;
		double Seconds = 0.0;
		double OnePercentLowFps = 0.0;
		double WorstFrameMs = 0.0;
		TArray<double> ReplyWaits;
		TArray<double> FirstWordWaits;
	};

	enum class EPhase : uint8 { WaitForModel, Cooldown, Settle, Measure, Drain };

	UPROPERTY()
	TObjectPtr<UNPCDialogSubsystem> Subsystem;

	UPROPERTY()
	TArray<TObjectPtr<ANPCActor>> NPCs;

	TArray<FName> NPCIds;
	TMap<FName, TArray<FNPCConversationEntry>> SavedHistories;
	TMap<FName, FNPCAttemptTracker> SavedAttempts;

	int32 Repeats = 0;
	int32 MaxFps = 0;
	int32 Repeat = 0;
	int32 Position = 0;
	bool bQuitWhenDone = false;
	bool bTookScreenshot = false;
	EPhase Phase = EPhase::WaitForModel;
	double PhaseStart = 0.0;
	double LastFrame = 0.0;
	TArray<double> FrameTimes;
	FSample Current;
	TArray<FSample> Samples[NumScenarios];

	// Requests in the order they were asked, which is also the order of the replies.
	struct FAsked { FName NPCId; double At = 0.0; bool bGotFirstWord = false; };
	TArray<FAsked> Pending;
	int32 QuestionIndex = 0;

	bool bOldSmoothFrameRate = false;
	float OldMaxFps = 0.0f;
	FString Csv;

	int32 Scenario() const { return (Position + Repeat) % NumScenarios; }
	int32 NumActive(int32 InScenario) const { return InScenario < 2 ? 1 : NPCIds.Num(); }
	static bool IsTalking(int32 InScenario) { return InScenario % 2 == 1; }
	FString ScenarioName(int32 InScenario) const;

	bool Tick(float);
	void StartCooldown();
	void StartScenario();
	void Ask(FName NPCId);
	void FinishMeasuring();
	void Finish();
	FString DescribeHardware() const;

	UFUNCTION()
	void HandleReply(const FString& Response);

	UFUNCTION()
	void HandleToken(FName NPCId, const FString& Token);
};
